#include "gekkonet.h"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
void Check(bool condition, const char* message)
{
	if (!condition)
	{
		std::fprintf(stderr, "FAIL %s\n", message);
		std::exit(1);
	}
}

enum class Draw
{
	Low,
	High,
	Legacy,
	Zero,
	Random
};
Draw draw;
constexpr unsigned badSeed = 1796672350;
unsigned legacySeed;

unsigned LegacyMagic(unsigned seed)
{
	// First UCRT outputs for three consecutive seconds.
	constexpr unsigned values[] = {32765, 0, 3};
	const unsigned expected = values[seed - (badSeed - 1)];
#ifdef _MSC_VER
	std::srand(seed);
	const auto actual = static_cast<unsigned>(std::rand());
	Check(actual == expected, "unexpected UCRT result");
	return actual;
#else
	return expected;
#endif
}

unsigned DrawMagic(std::uniform_int_distribution<unsigned>& magic, std::random_device& rd)
{
	Check(magic.min() == 1 && magic.max() == 65535, "session ID range");
	switch (draw)
	{
	case Draw::Low:
		return magic.min();
	case Draw::High:
		return magic.max();
	case Draw::Legacy:
	case Draw::Zero:
		return LegacyMagic(legacySeed);
	default:
		return magic(rd);
	}
}
}

#include "backend.inc"

namespace
{
using Packet = std::vector<unsigned char>;
struct Endpoint
{
	std::vector<Packet> m_inbox;
	unsigned m_magic = 0;
	int m_requests = 0;
	int m_responses = 0;
	int m_disconnects = 0;
};

Endpoint peers[2];

void Send(GekkoNetAddress* address, const char* data, int length)
{
	const auto to = *static_cast<unsigned char*>(address->data);
	Check(to < 2 && length >= 4, "invalid address or header");
	auto& sender = peers[1 - to];
	auto& receiver = peers[to];
	Packet packet(data, data + length);
	// Pinned zpp wire format: type, little-endian destination, variant tag, payload.
	const unsigned destination = packet[1] | (packet[2] << 8);
	if (packet[0] == 4 || packet[0] == 5)
	{
		Check(length == 6 && packet[3] == 2, "sync wire format");
		const unsigned source = packet[4] | (packet[5] << 8);
		if (packet[0] == 4)
		{
			Check(destination == 0, "sync request must use the sentinel");
			sender.m_magic = source;
			++sender.m_requests;
		}
		else
		{
			Check(destination && destination == receiver.m_magic && source == sender.m_magic, "sync response IDs");
			++sender.m_responses;
		}
	}
	if (packet[0] == 8)
	{
		Check(length == 4 && packet[3] == 5 && destination && destination == receiver.m_magic, "disconnect wire format");
		++sender.m_disconnects;
	}
	receiver.m_inbox.push_back(std::move(packet));
}

// The adapter has no context pointer. Each callback owns its batch until the next poll.
template<unsigned char Id>
GekkoNetResult** Receive(int* count)
{
	static unsigned char from = 1 - Id;
	static std::vector<Packet> batch;
	static std::vector<GekkoNetResult> results;
	static std::vector<GekkoNetResult*> pointers;
	batch.clear();
	batch.swap(peers[Id].m_inbox);
	results.resize(batch.size());
	pointers.resize(batch.size());
	for (size_t i = 0; i < batch.size(); ++i)
	{
		results[i] = {{&from, 1}, static_cast<unsigned>(batch[i].size()), batch[i].data()};
		pointers[i] = &results[i];
	}
	*count = static_cast<int>(batch.size());
	return pointers.data();
}

struct Session
{
	GekkoSession* m_session = nullptr;
	GekkoNetAdapter m_adapter{};
	bool m_started = false;
	bool m_connected = false;

	void Start(unsigned char id, Draw mode)
	{
		draw = mode;
		legacySeed = (mode == Draw::Low || mode == Draw::Zero) ? badSeed : badSeed - 1 + id * 2;
		Check(gekko_create(&m_session, GekkoGameSession), "create");
		GekkoConfig config{};
		config.num_players = 2;
		config.input_size = config.state_size = 1;
		gekko_start(m_session, &config);
		m_adapter = {Send, id ? Receive<1> : Receive<0>, [](void*) {}};
		gekko_net_adapter_set(m_session, &m_adapter);
		for (unsigned char player = 0; player < 2; ++player)
		{
			GekkoNetAddress address{&player, 1};
			auto type = player == id ? GekkoLocalPlayer : GekkoRemotePlayer;
			Check(gekko_add_actor(m_session, type, &address) == player, "add actor");
		}
	}

	void Update()
	{
		int count;
		gekko_update_session(m_session, &count);
		auto events = gekko_session_events(m_session, &count);
		for (int i = 0; i < count; ++i)
		{
			m_connected |= events[i]->type == GekkoPlayerConnected;
			m_started |= events[i]->type == GekkoSessionStarted;
		}
	}

	~Session()
	{
		gekko_destroy(&m_session);
	}
};

void Run(Draw left, Draw right, int leaving)
{
	for (auto& peer : peers)
		peer = {};
	Session sessions[2];
	sessions[0].Start(0, left);
	sessions[1].Start(1, right);
	for (int poll = 0; poll < 32 && !(sessions[0].m_started && sessions[1].m_started); ++poll)
		for (auto& session : sessions)
			session.Update();

	std::printf("IDs %u/%u, responses %d/%d, started %d/%d\n", peers[0].m_magic, peers[1].m_magic,
	            peers[0].m_responses, peers[1].m_responses, sessions[0].m_started, sessions[1].m_started);
	Check(peers[0].m_requests && peers[1].m_requests, "missing sync requests");
	if (left == Draw::Zero || right == Draw::Zero)
	{
		Check(!peers[leaving].m_magic && peers[1 - leaving].m_magic, "legacy zero fixture");
		Check(!sessions[0].m_started && !sessions[1].m_started, "legacy zero started");
		Check(!peers[0].m_responses && !peers[1].m_responses, "unexpected response to zero");
		Check(gekko_disconnect_actor(sessions[1 - leaving].m_session, 1 - leaving), "leave");
		Check(!peers[1 - leaving].m_disconnects, "disconnect addressed to zero");
		return;
	}

	unsigned char inputs[] = {0x5a, 0xa5};
	for (int i = 0; i < 2; ++i)
	{
		Check(sessions[i].m_connected && sessions[i].m_started, "sync did not finish in 32 polls");
		const auto mode = i ? right : left;
		Check(peers[i].m_magic != 0, "reserved session ID");
		if (mode == Draw::Low || mode == Draw::High)
			Check(peers[i].m_magic == (mode == Draw::Low ? 1 : 65535), "distribution endpoint");
		if (mode == Draw::Legacy)
			Check(peers[i].m_magic == LegacyMagic(badSeed - 1 + 2 * i), "legacy ID");
		gekko_add_local_input(sessions[i].m_session, i, &inputs[i]);
		gekko_send_local_inputs(sessions[i].m_session);
	}
	for (int i = 0; i < 2; ++i)
	{
		auto session = sessions[i].m_session;
		gekko_receive(session);
		unsigned char input;
		Check(gekko_received_input(session, 1 - i, 0, &input) && input == inputs[1 - i], "remote input");
		sessions[i].Update();
		Check(gekko_current_frame(session) == 1, "frame 0 did not advance");
	}

	Check(gekko_disconnect_actor(sessions[leaving].m_session, leaving), "leave");
	auto other = sessions[1 - leaving].m_session;
	gekko_receive(other);
	int count;
	auto events = gekko_session_events(other, &count);
	for (int i = 0; i < count; ++i)
		if (events[i]->type == GekkoPlayerDisconnected && events[i]->data.disconnected.handle == leaving)
		{
			Check(peers[leaving].m_disconnects > 0, "missing disconnect packet");
			std::puts("frame 0 inputs exchanged, disconnect received");
			return;
		}
	Check(false, "missing disconnect event");
}
}

int main(int argc, char** argv)
{
	Check(argc == 2, "expected a test case");
	const std::string_view name = argv[1];
	if (name == "healthy")
		Run(Draw::Random, Draw::Random, 0);
	else
	{
		Check(name == "left" || name == "right" || name == "mixed" || name == "zero", "unknown case");
		// Destroy both sessions, then reconnect at the same addresses with roles reversed.
		const auto affected = name == "zero" ? Draw::Zero : Draw::Low;
		const auto healthy = name == "mixed" ? Draw::Legacy : Draw::High;
		const int first = name == "right" ? 1 : 0;
		for (int side : {first, 1 - first})
			Run(side ? healthy : affected, side ? affected : healthy, side);
	}
}
