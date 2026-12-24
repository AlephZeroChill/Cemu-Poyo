#include "CubebAPI.h"

#if BOOST_OS_WINDOWS
#include <combaseapi.h>
#include <mmreg.h>
#include <mmsystem.h>
#pragma comment(lib, "Avrt.lib")
#pragma comment(lib, "ksuser.lib")
#endif


void CubebAPI::state_cb(cubeb_stream* stream, void* user, cubeb_state state)
{
	if (!stream || !user)
		return;

	auto* thisptr = static_cast<CubebAPI*>(user);
	switch (state)
	{
	case CUBEB_STATE_STARTED:
		thisptr->m_is_playing.store(true, std::memory_order_release);
		thisptr->m_stream_error.store(false, std::memory_order_release);
		break;
	case CUBEB_STATE_STOPPED:
	case CUBEB_STATE_DRAINED:
		thisptr->m_is_playing.store(false, std::memory_order_release);
		break;
	case CUBEB_STATE_ERROR:
		thisptr->m_is_playing.store(false, std::memory_order_release);
		thisptr->m_stream_error.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force, "Cubeb: audio stream entered error state; will reset and restart on next Play()");
		break;
	default:
		break;
	}
}

long CubebAPI::data_cb(cubeb_stream* stream, void* user, const void* inputbuffer, void* outputbuffer, long nframes)
{
	if (!user || !outputbuffer || nframes <= 0)
		return nframes;

	auto* thisptr = static_cast<CubebAPI*>(user);
	const uint32 delayBlocks = thisptr->GetAudioDelay();

	std::lock_guard<std::mutex> lock(thisptr->m_mutex);
	thisptr->m_ring.Pull(outputbuffer, static_cast<size_t>(nframes), delayBlocks);
	return nframes;
}

CubebAPI::CubebAPI(cubeb_devid devid, uint32 samplerate, uint32 channels, uint32 samples_per_block,
                   uint32 bits_per_sample)
	: IAudioAPI(samplerate, channels, samples_per_block, bits_per_sample)
	, m_ring(samplerate, channels, samples_per_block, bits_per_sample, kBlockCount)
{
	cubeb_stream_params output_params;

	output_params.format = CUBEB_SAMPLE_S16LE;
	output_params.rate = samplerate;
	output_params.channels = channels;
	output_params.prefs = CUBEB_STREAM_PREF_NONE;

	switch (channels)
	{
	case 8:
		output_params.layout = CUBEB_LAYOUT_3F4_LFE;
		break;
	case 6:
		output_params.layout = CUBEB_LAYOUT_3F2_LFE_BACK;
		break;
	case 4:
		output_params.layout = CUBEB_LAYOUT_QUAD;
		break;
	case 2:
		output_params.layout = CUBEB_LAYOUT_STEREO;
		break;
	default:
		output_params.layout = CUBEB_LAYOUT_MONO;
		break;
	}

	uint32 latency = 0;
	if (cubeb_get_min_latency(s_context, &output_params, &latency) != CUBEB_OK || latency == 0)
		latency = std::max<uint32>(1u, samplerate / 100u);

	if (cubeb_stream_init(s_context, &m_stream, "Cemu Cubeb output",
	                      nullptr, nullptr,
	                      devid, &output_params,
	                      latency, data_cb, state_cb, this) != CUBEB_OK)
	{
		throw std::runtime_error("can't initialize cubeb device");
	}
}

CubebAPI::~CubebAPI()
{
	if (m_stream)
	{
		Stop();
		cubeb_stream_destroy(m_stream);
	}
}

bool CubebAPI::NeedAdditionalBlocks() const
{
	return m_ring.NeedAdditionalBlocks(GetAudioDelay());
}

bool CubebAPI::FeedBlock(sint16* data)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_ring.PushBlock(data, GetAudioDelay());
}

bool CubebAPI::Play()
{
	if (m_is_playing.load(std::memory_order_acquire) && !m_stream_error.load(std::memory_order_acquire))
		return true;

	const bool hadError = m_stream_error.exchange(false, std::memory_order_acq_rel);
	if (hadError)
	{
		cubeb_stream_stop(m_stream);
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.Clear();
	}
	else
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.TrimToTarget(GetAudioDelay());
	}

	if (cubeb_stream_start(m_stream) == CUBEB_OK)
	{
		m_is_playing.store(true, std::memory_order_release);
		return true;
	}

	return false;
}

bool CubebAPI::Stop()
{
	const bool wasPlaying = m_is_playing.load(std::memory_order_acquire);
	const bool hadError = m_stream_error.exchange(false, std::memory_order_acq_rel);
	bool ok = true;
	if (wasPlaying || hadError)
	{
		ok = (cubeb_stream_stop(m_stream) == CUBEB_OK);
		m_is_playing.store(false, std::memory_order_release);
	}
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.Clear();
	}
	return ok;
}

void CubebAPI::NotifyDiscontinuity()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_ring.NotifyDiscontinuity();
}

void CubebAPI::SetVolume(sint32 volume)
{
	IAudioAPI::SetVolume(volume);
	cubeb_stream_set_volume(m_stream, (float)volume / 100.0f);
}


bool CubebAPI::InitializeStatic()
{
	if (cubeb_init(&s_context, "Cemu Cubeb", nullptr))
	{
		cemuLog_log(LogType::Force, "can't create cubeb audio api");
		return false;
	}
	return true;
}

void CubebAPI::Destroy()
{
	if (s_context)
		cubeb_destroy(s_context);
}

std::vector<IAudioAPI::DeviceDescriptionPtr> CubebAPI::GetDevices()
{
	std::vector<DeviceDescriptionPtr> result;
	// Add the default device to the list
	auto defaultDevice = std::make_shared<CubebDeviceDescription>(nullptr, "default", L"Default Device");
	result.emplace_back(defaultDevice);

	cubeb_device_collection devices;
	if (cubeb_enumerate_devices(s_context, CUBEB_DEVICE_TYPE_OUTPUT, &devices) != CUBEB_OK)
		return result;

	result.reserve(devices.count + 1); // The default device already occupies one element

	for (size_t i = 0; i < devices.count; ++i)
	{
		// const auto& device = devices.device[i];
		if (devices.device[i].state == CUBEB_DEVICE_STATE_ENABLED)
		{
			auto device = std::make_shared<CubebDeviceDescription>(devices.device[i].devid, devices.device[i].device_id,
																   boost::nowide::widen(
																	   devices.device[i].friendly_name));
			result.emplace_back(device);
		}
	}

	cubeb_device_collection_destroy(s_context, &devices);

	return result;
}
