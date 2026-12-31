// Headless Vulkan GPU differential oracle: executes legacy GLSL-compiled SPIR-V vs direct SPIR-V
// on the real GPU with identical deterministic inputs and diffs every VS varying/position/streamout
// and every PS MRT color/depth/discard output across the full shader corpus.
#undef VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "VK error %d at %s:%d: %s\n", (int)r_, __FILE__, __LINE__, #x); exit(1); } } while (0)

struct ShaderMeta
{
	std::string name;
	uint32_t type = 0; // 0=VS, 1=PS
	int32_t ufBind = -1;
	uint32_t ufSize = 0;
	int32_t locWS = -1, locZ = -1, locAttr = -1;
	uint32_t attrCnt = 0;
	int32_t locAlphaRef = -1, locAlphaFunc = -1;
	int32_t locPtSz = -1, locFragCoord = -1;
	int32_t locVpi = -1;
	int32_t locSb[4] = { -1, -1, -1, -1 };
	int32_t locSbEn = -1;
	uint32_t outMask = 0;
};

struct BindingInfo
{
	uint32_t set = 0;
	uint32_t binding = 0;
	VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	uint32_t imgDim = 1; // SpvDim: 0=1D, 1=2D, 2=3D, 3=Cube
	bool imgArrayed = false;
};

struct ReflectedMod
{
	std::vector<uint32_t> code;
	std::vector<BindingInfo> bindings;
	std::set<uint32_t> inLocs;
	std::set<uint32_t> outLocs;
	std::map<uint32_t, bool> outIsInt; // true if integer output
	bool writesPointSize = false;
	bool writesFragDepth = false;
	bool hasStreamout = false;
	uint32_t stageSet = 0;
};

static bool loadFileU32(const std::string& path, std::vector<uint32_t>& out)
{
	std::ifstream f(path, std::ios::binary | std::ios::ate);
	if (!f)
		return false;
	size_t n = (size_t)f.tellg();
	if (n == 0 || (n & 3) != 0)
		return false;
	out.resize(n / 4);
	f.seekg(0);
	f.read((char*)out.data(), n);
	return true;
}

static ReflectedMod reflectSpv(const std::vector<uint32_t>& code, bool isVS)
{
	ReflectedMod m;
	m.code = code;
	m.stageSet = isVS ? 0 : 1;
	const uint32_t* w = code.data();
	size_t n = code.size();

	struct TypeRec { uint32_t op = 0, a = 0, b = 0, c = 0; };
	std::unordered_map<uint32_t, TypeRec> ty;
	std::unordered_map<uint32_t, uint32_t> decSet, decBind, decLoc, decBuiltIn;
	std::unordered_set<uint32_t> decBufferBlock;
	std::vector<std::array<uint32_t, 3>> vars;

	for (size_t i = 5; i < n;)
	{
		uint32_t op = w[i] & 0xFFFFu;
		uint32_t len = w[i] >> 16;
		if (len == 0 || i + len > n)
			break;
		if (op == 71 && len >= 3) // OpDecorate
		{
			uint32_t target = w[i + 1], dec = w[i + 2];
			if (dec == 34 && len >= 4) decSet[target] = w[i + 3];
			else if (dec == 33 && len >= 4) decBind[target] = w[i + 3];
			else if (dec == 30 && len >= 4) decLoc[target] = w[i + 3];
			else if (dec == 11 && len >= 4) decBuiltIn[target] = w[i + 3];
			else if (dec == 3) decBufferBlock.insert(target);
		}
		else if (op == 72 && len >= 5) // OpMemberDecorate
		{
			uint32_t dec = w[i + 3];
			if (dec == 11 && w[i + 4] == 1) // BuiltIn PointSize
				m.writesPointSize = true;
		}
		else if (op == 21 && len >= 4) ty[w[i + 1]] = { op, w[i + 2], w[i + 3], 0 }; // OpTypeInt
		else if (op == 22 && len >= 3) ty[w[i + 1]] = { op, w[i + 2], 0, 0 }; // OpTypeFloat
		else if (op == 23 && len >= 4) ty[w[i + 1]] = { op, w[i + 2], w[i + 3], 0 }; // OpTypeVector
		else if (op == 25 && len >= 7) ty[w[i + 1]] = { op, w[i + 3], w[i + 5], 0 }; // OpTypeImage (dim, arrayed)
		else if (op == 27 && len >= 3) ty[w[i + 1]] = { op, w[i + 2], 0, 0 }; // OpTypeSampledImage
		else if (op == 28 && len >= 4) ty[w[i + 1]] = { op, w[i + 2], 0, 0 }; // OpTypeArray
		else if (op == 29 && len >= 3) ty[w[i + 1]] = { op, w[i + 2], 0, 0 }; // OpTypeRuntimeArray
		else if (op == 30 && len >= 2) ty[w[i + 1]] = { op, 0, 0, 0 }; // OpTypeStruct
		else if (op == 32 && len >= 4) ty[w[i + 1]] = { op, w[i + 3], w[i + 2], 0 }; // OpTypePointer (pointee, sc)
		else if (op == 59 && len >= 4) vars.push_back({ w[i + 1], w[i + 2], w[i + 3] }); // OpVariable
		i += len;
	}

	for (const auto& v : vars)
	{
		uint32_t ptrTy = v[0], id = v[1], sc = v[2];
		uint32_t elemTy = ty[ptrTy].a;
		if (sc == 1) // Input
		{
			if (decLoc.count(id))
				m.inLocs.insert(decLoc[id]);
		}
		else if (sc == 3) // Output
		{
			if (decBuiltIn.count(id) && decBuiltIn[id] == 22) // FragDepth
				m.writesFragDepth = true;
			if (decLoc.count(id))
			{
				uint32_t loc = decLoc[id];
				m.outLocs.insert(loc);
				uint32_t base = elemTy;
				while (ty[base].op == 23 || ty[base].op == 28)
					base = ty[base].a;
				m.outIsInt[loc] = (ty[base].op == 21);
			}
		}
		else if (sc == 2 || sc == 12 || sc == 0) // Uniform / StorageBuffer / UniformConstant
		{
			if (!decBind.count(id))
				continue;
			uint32_t base = elemTy;
			while (ty[base].op == 28 || ty[base].op == 29)
				base = ty[base].a;
			BindingInfo bi{};
			bi.set = decSet.count(id) ? decSet[id] : m.stageSet;
			bi.binding = decBind[id];
			if (sc == 12 || decBufferBlock.count(base))
			{
				bi.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
				m.hasStreamout = true;
			}
			else if (sc == 2)
			{
				bi.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			}
			else if (ty[base].op == 27) // SampledImage
			{
				bi.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				uint32_t imgT = ty[base].a;
				bi.imgDim = ty[imgT].a;
				bi.imgArrayed = (ty[imgT].b != 0);
			}
			else
			{
				bi.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
			}
			m.stageSet = bi.set;
			m.bindings.push_back(bi);
		}
	}
	std::sort(m.bindings.begin(), m.bindings.end(), [](const BindingInfo& a, const BindingInfo& b) {
		return a.binding < b.binding;
	});
	return m;
}

static std::vector<uint32_t> compileGlsl(const std::string& src, EShLanguage lang)
{
	TBuiltInResource res = *GetDefaultResources();
	res.maxDrawBuffers = 32;
	res.maxVertexOutputVectors = 32;
	res.maxFragmentInputVectors = 32;
	res.maxVertexOutputComponents = 128;
	res.maxFragmentInputComponents = 128;
	res.maxVaryingFloats = 128;
	res.maxVaryingVectors = 32;
	res.maxVaryingComponents = 128;

	glslang::TShader sh(lang);
	const char* s = src.c_str();
	sh.setStrings(&s, 1);
	sh.setEnvInput(glslang::EShSourceGlsl, lang, glslang::EShClientVulkan, 100);
	sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
	sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
	EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
	if (!sh.parse(&res, 450, false, msgs))
	{
		fprintf(stderr, "Harness GLSL parse failed:\n%s\n%s\n", sh.getInfoLog(), src.c_str());
		exit(1);
	}
	glslang::TProgram pr;
	pr.addShader(&sh);
	if (!pr.link(msgs) || !pr.mapIO())
	{
		fprintf(stderr, "Harness GLSL link failed:\n%s\n", pr.getInfoLog());
		exit(1);
	}
	std::vector<uint32_t> spv;
	spv::SpvBuildLogger lg;
	glslang::SpvOptions opt{};
	opt.disableOptimizer = true;
	glslang::GlslangToSpv(*pr.getIntermediate(lang), spv, &lg, &opt);
	return spv;
}

struct VkCtx
{
	VkInstance inst = VK_NULL_HANDLE;
	VkPhysicalDevice pd = VK_NULL_HANDLE;
	VkDevice dev = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	uint32_t qFam = 0;
	VkCommandPool cmdPool = VK_NULL_HANDLE;
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	VkDescriptorPool descPool = VK_NULL_HANDLE;
	VkPhysicalDeviceMemoryProperties memProps{};

	uint32_t findMemType(uint32_t bits, VkMemoryPropertyFlags flags) const
	{
		for (uint32_t i = 0; i < memProps.memoryTypeCount; i++)
		{
			if ((bits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & flags) == flags)
				return i;
		}
		fprintf(stderr, "Failed to find memory type bits=0x%x flags=0x%x\n", bits, flags);
		exit(1);
	}

	struct Buf
	{
		VkBuffer buf = VK_NULL_HANDLE;
		VkDeviceMemory mem = VK_NULL_HANDLE;
		void* mapped = nullptr;
		VkDeviceSize size = 0;
	};

	Buf createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props, bool map = true)
	{
		Buf b{};
		b.size = size;
		VkBufferCreateInfo ci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
		ci.size = size;
		ci.usage = usage;
		ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VKC(vkCreateBuffer(dev, &ci, nullptr, &b.buf));
		VkMemoryRequirements req{};
		vkGetBufferMemoryRequirements(dev, b.buf, &req);
		VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
		ai.allocationSize = req.size;
		ai.memoryTypeIndex = findMemType(req.memoryTypeBits, props);
		VKC(vkAllocateMemory(dev, &ai, nullptr, &b.mem));
		VKC(vkBindBufferMemory(dev, b.buf, b.mem, 0));
		if (map)
			VKC(vkMapMemory(dev, b.mem, 0, size, 0, &b.mapped));
		return b;
	}

	struct Tex
	{
		VkImage img = VK_NULL_HANDLE;
		VkDeviceMemory mem = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VkSampler sampler = VK_NULL_HANDLE;
	};

	Tex createDeterministicTex(VkImageType imgType, VkImageViewType viewType, uint32_t w, uint32_t h, uint32_t d, uint32_t layers, uint32_t mips, uint32_t seed)
	{
		Tex t{};
		VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		ici.imageType = imgType;
		ici.format = VK_FORMAT_R32G32B32A32_SFLOAT;
		ici.extent = { w, h, d };
		ici.mipLevels = mips;
		ici.arrayLayers = layers;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (viewType == VK_IMAGE_VIEW_TYPE_CUBE || viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
			ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
		VKC(vkCreateImage(dev, &ici, nullptr, &t.img));
		VkMemoryRequirements req{};
		vkGetImageMemoryRequirements(dev, t.img, &req);
		VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
		ai.allocationSize = req.size;
		ai.memoryTypeIndex = findMemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		VKC(vkAllocateMemory(dev, &ai, nullptr, &t.mem));
		VKC(vkBindImageMemory(dev, t.img, t.mem, 0));

		// Build staging data for all mips/layers/slices
		std::vector<float> pixels;
		struct MipCopy { VkDeviceSize off; uint32_t mip, mw, mh, md; };
		std::vector<MipCopy> copies;
		for (uint32_t mip = 0; mip < mips; mip++)
		{
			uint32_t mw = std::max(1u, w >> mip);
			uint32_t mh = std::max(1u, h >> mip);
			uint32_t md = std::max(1u, d >> mip);
			VkDeviceSize off = pixels.size() * sizeof(float);
			copies.push_back({ off, mip, mw, mh, md });
			for (uint32_t lay = 0; lay < layers; lay++)
			{
				for (uint32_t z = 0; z < md; z++)
				{
					for (uint32_t y = 0; y < mh; y++)
					{
						for (uint32_t x = 0; x < mw; x++)
						{
							float fx = (x + 0.5f) / (float)mw;
							float fy = (y + 0.5f) / (float)mh;
							float fz = (z + 0.5f) / (float)md;
							float fl = (lay + 1.0f) / (float)(layers + 1);
							float fm = 0.25f * (float)mip;
							float r = 0.1f + 0.7f * fx + 0.15f * fl + fm * 0.1f;
							float g = 0.15f + 0.65f * fy + 0.2f * fz + 0.05f * (float)((seed + lay) & 3);
							float b = 0.2f + 0.5f * (1.0f - fx) + 0.25f * fl - fm * 0.08f;
							float a = 0.1f + 0.8f * (0.5f * fx + 0.5f * fy);
							pixels.push_back(r);
							pixels.push_back(g);
							pixels.push_back(b);
							pixels.push_back(a);
						}
					}
				}
			}
		}

		Buf staging = createBuffer(pixels.size() * sizeof(float), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		memcpy(staging.mapped, pixels.data(), pixels.size() * sizeof(float));

		VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
		bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		VKC(vkResetCommandBuffer(cmd, 0));
		VKC(vkBeginCommandBuffer(cmd, &bi));

		VkImageMemoryBarrier bar{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
		bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bar.image = t.img;
		bar.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, layers };
		bar.srcAccessMask = 0;
		bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &bar);

		for (const auto& mc : copies)
		{
			VkBufferImageCopy reg{};
			reg.bufferOffset = mc.off;
			reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mc.mip, 0, layers };
			reg.imageExtent = { mc.mw, mc.mh, mc.md };
			vkCmdCopyBufferToImage(cmd, staging.buf, t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
		}

		bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		bar.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &bar);

		VKC(vkEndCommandBuffer(cmd));
		submitAndWait();

		vkUnmapMemory(dev, staging.mem);
		vkDestroyBuffer(dev, staging.buf, nullptr);
		vkFreeMemory(dev, staging.mem, nullptr);

		VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		vci.image = t.img;
		vci.viewType = viewType;
		vci.format = VK_FORMAT_R32G32B32A32_SFLOAT;
		vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, layers };
		VKC(vkCreateImageView(dev, &vci, nullptr, &t.view));

		VkSamplerCreateInfo sci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
		sci.magFilter = VK_FILTER_NEAREST; // NEAREST avoids minor FP rounding diffs across drivers on R32F
		sci.minFilter = VK_FILTER_NEAREST;
		sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
		sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
		sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
		sci.maxLod = (float)mips;
		VKC(vkCreateSampler(dev, &sci, nullptr, &t.sampler));
		return t;
	}

	void submitAndWait()
	{
		VKC(vkResetFences(dev, 1, &fence));
		VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
		si.commandBufferCount = 1;
		si.pCommandBuffers = &cmd;
		VKC(vkQueueSubmit(queue, 1, &si, fence));
		VKC(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
	}

	void init()
	{
		VkApplicationInfo ai{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
		ai.pApplicationName = "shader_oracle";
		ai.apiVersion = VK_API_VERSION_1_3;
		VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
		ici.pApplicationInfo = &ai;
		VKC(vkCreateInstance(&ici, nullptr, &inst));

		uint32_t n = 0;
		VKC(vkEnumeratePhysicalDevices(inst, &n, nullptr));
		std::vector<VkPhysicalDevice> pds(n);
		VKC(vkEnumeratePhysicalDevices(inst, &n, pds.data()));
		pd = pds[0];
		for (auto p : pds)
		{
			VkPhysicalDeviceProperties props{};
			vkGetPhysicalDeviceProperties(p, &props);
			if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)
			{
				pd = p;
				break;
			}
		}
		VkPhysicalDeviceProperties props{};
		vkGetPhysicalDeviceProperties(pd, &props);
		printf("GPU: %s\n", props.deviceName);
		vkGetPhysicalDeviceMemoryProperties(pd, &memProps);

		uint32_t qn = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
		std::vector<VkQueueFamilyProperties> qps(qn);
		vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qps.data());
		for (uint32_t i = 0; i < qn; i++)
		{
			if (qps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
			{
				qFam = i;
				break;
			}
		}

		float prio = 1.0f;
		VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
		qci.queueFamilyIndex = qFam;
		qci.queueCount = 1;
		qci.pQueuePriorities = &prio;

		VkPhysicalDeviceVulkan13Features f13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
		f13.dynamicRendering = VK_TRUE;

		VkPhysicalDeviceFeatures feats{};
		feats.geometryShader = VK_TRUE;
		feats.independentBlend = VK_TRUE;
		feats.imageCubeArray = VK_TRUE;
		feats.robustBufferAccess = VK_TRUE;
		feats.vertexPipelineStoresAndAtomics = VK_TRUE;
		feats.fragmentStoresAndAtomics = VK_TRUE;

		const char* exts[] = { VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME };
		VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
		dci.pNext = &f13;
		dci.queueCreateInfoCount = 1;
		dci.pQueueCreateInfos = &qci;
		dci.enabledExtensionCount = 1;
		dci.ppEnabledExtensionNames = exts;
		dci.pEnabledFeatures = &feats;
		VKC(vkCreateDevice(pd, &dci, nullptr, &dev));
		vkGetDeviceQueue(dev, qFam, 0, &queue);

		VkCommandPoolCreateInfo cpci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
		cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		cpci.queueFamilyIndex = qFam;
		VKC(vkCreateCommandPool(dev, &cpci, nullptr, &cmdPool));

		VkCommandBufferAllocateInfo cbai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		cbai.commandPool = cmdPool;
		cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cbai.commandBufferCount = 1;
		VKC(vkAllocateCommandBuffers(dev, &cbai, &cmd));

		VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
		VKC(vkCreateFence(dev, &fci, nullptr, &fence));

		VkDescriptorPoolSize psizes[] = {
			{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4096 },
			{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096 },
			{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1024 },
		};
		VkDescriptorPoolCreateInfo dpci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
		dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
		dpci.maxSets = 512;
		dpci.poolSizeCount = 3;
		dpci.pPoolSizes = psizes;
		VKC(vkCreateDescriptorPool(dev, &dpci, nullptr, &descPool));
	}
};

static uint32_t packAttrFlags(uint32_t endian, uint32_t mode, bool isSigned, bool is16bit, bool isScaled, bool isIntOne, uint32_t validMask, uint32_t s0, uint32_t s1, uint32_t s2, uint32_t s3)
{
	return (endian & 3u) |
		((mode & 7u) << 2) |
		((isSigned ? 1u : 0u) << 5) |
		((is16bit ? 1u : 0u) << 6) |
		((isScaled ? 1u : 0u) << 7) |
		((isIntOne ? 1u : 0u) << 8) |
		((validMask & 0xFu) << 9) |
		((s0 & 7u) << 13) |
		((s1 & 7u) << 16) |
		((s2 & 7u) << 19) |
		((s3 & 7u) << 22);
}

static bool floatsClose(float a, float b, float absTol = 1e-4f, float relTol = 1e-3f)
{
	if (std::isnan(a) && std::isnan(b))
		return true;
	if (std::isnan(a) || std::isnan(b))
		return false;
	if (std::isinf(a) || std::isinf(b))
		return (a == b);
	float d = std::fabs(a - b);
	if (d <= absTol)
		return true;
	float m = std::max(std::fabs(a), std::fabs(b));
	return d <= relTol * m;
}

static uint32_t floatToBits(float f)
{
	uint32_t u;
	memcpy(&u, &f, 4);
	return u;
}

static uint16_t floatToHalf(float f)
{
	uint32_t x = floatToBits(f);
	uint32_t sign = (x >> 16) & 0x8000u;
	int32_t exp = ((x >> 23) & 0xFF) - 127 + 15;
	uint32_t mant = (x >> 13) & 0x3FFu;
	if (exp <= 0) return (uint16_t)sign;
	if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
	return (uint16_t)(sign | (exp << 10) | mant);
}

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		fprintf(stderr, "usage: %s <oracle_corpus_dir> [--filter <substr>] [--max <N>]\n", argv[0]);
		return 1;
	}
	const std::string dir = argv[1];
	std::string filter;
	uint32_t maxShaders = UINT32_MAX;
	for (int i = 2; i < argc; i++)
	{
		if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc)
			filter = argv[++i];
		else if (strcmp(argv[i], "--max") == 0 && i + 1 < argc)
			maxShaders = (uint32_t)atoi(argv[++i]);
	}

	glslang::InitializeProcess();

	// Load oracle_meta.tsv
	std::vector<ShaderMeta> metas;
	std::unordered_set<std::string> seenNames;
	{
		std::ifstream mf(dir + "/oracle_meta.tsv");
		if (!mf)
		{
			fprintf(stderr, "failed to open %s/oracle_meta.tsv\n", dir.c_str());
			return 1;
		}
		std::string line;
		std::getline(mf, line); // header
		while (std::getline(mf, line))
		{
			if (line.empty()) continue;
			std::istringstream iss(line);
			ShaderMeta m{};
			iss >> m.name >> m.type >> m.ufBind >> m.ufSize >> m.locWS >> m.locZ >> m.locAttr >> m.attrCnt
				>> m.locAlphaRef >> m.locAlphaFunc >> m.locPtSz >> m.locFragCoord >> m.locVpi
				>> m.locSb[0] >> m.locSb[1] >> m.locSb[2] >> m.locSb[3] >> m.locSbEn >> m.outMask;
			if (!filter.empty() && m.name.find(filter) == std::string::npos)
				continue;
			if (!seenNames.insert(m.name).second)
				continue;
			metas.push_back(std::move(m));
			if (metas.size() >= maxShaders)
				break;
		}
	}
	printf("Loaded %zu unique shaders from %s\n", metas.size(), dir.c_str());

	VkCtx vk{};
	vk.init();

	// Shared deterministic resources
	auto tex1D = vk.createDeterministicTex(VK_IMAGE_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D, 16, 1, 1, 1, 3, 1);
	auto tex2D = vk.createDeterministicTex(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, 16, 16, 1, 1, 3, 2);
	auto tex2DArr = vk.createDeterministicTex(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 16, 16, 1, 8, 3, 3);
	auto texCubeArr = vk.createDeterministicTex(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, 16, 16, 1, 12, 3, 4);
	auto tex3D = vk.createDeterministicTex(VK_IMAGE_TYPE_3D, VK_IMAGE_VIEW_TYPE_3D, 8, 8, 8, 1, 3, 5);

	auto pickTex = [&](const BindingInfo& bi) -> const VkCtx::Tex& {
		if (bi.imgDim == 0) return tex1D;
		if (bi.imgDim == 2) return tex3D;
		if (bi.imgDim == 3) return texCubeArr;
		if (bi.imgArrayed) return tex2DArr;
		return tex2D;
	};

	static constexpr uint32_t kUboBytes = 65536;
	auto uboBuf = vk.createBuffer(kUboBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	std::array<VkCtx::Buf, 16> cbankBufs{};
	for (uint32_t b = 0; b < 16; b++)
	{
		cbankBufs[b] = vk.createBuffer(kUboBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		float* p = (float*)cbankBufs[b].mapped;
		for (uint32_t i = 0; i < kUboBytes / 4; i++)
		{
			uint32_t h = (i * 2654435761u) ^ (b * 2246822519u) ^ 0x5A3C961Fu;
			float v = ((float)(h & 0xFFFFu) / 32767.5f) - 1.0f; // [-1, 1]
			// Keep |p[i]| >= 1.15 so integer casts like int(cbank[5].z) used as divisors don't truncate to 0
			p[i] = ((v >= 0.0f) ? 1.15f : -1.15f) + v * 1.35f;
		}
	}

	// Deterministic vertex input buffers (16 bindings, 16 vertices each, uvec4)
	static constexpr uint32_t kNumVerts = 8;
	static constexpr uint32_t kNumInst = 2;
	static constexpr uint32_t kTotalVerts = kNumVerts * kNumInst;
	std::array<VkCtx::Buf, 32> vtxBufs{};
	// Mode table cycled across attributes & passes to cover all 8 decode modes + endian swaps
	const std::vector<uint32_t> kTestFlags = {
		packAttrFlags(0, 0, false, false, false, false, 0xF, 0, 1, 2, 3), // raw float32
		packAttrFlags(0, 1, false, true,  false, false, 0xF, 0, 1, 2, 3), // float16
		packAttrFlags(0, 2, false, false, false, false, 0xF, 0, 1, 2, 3), // unorm8
		packAttrFlags(0, 3, true,  false, false, false, 0xF, 0, 1, 2, 3), // snorm8
		packAttrFlags(0, 4, false, true,  false, false, 0xF, 0, 1, 2, 3), // unorm16
		packAttrFlags(0, 5, true,  true,  false, false, 0xF, 0, 1, 2, 3), // snorm16
		packAttrFlags(0, 6, true,  false, false, false, 0xF, 0, 1, 2, 3), // 2_10_10_10 signed
		packAttrFlags(0, 6, false, false, false, false, 0xF, 0, 1, 2, 3), // 2_10_10_10 unsigned
		packAttrFlags(0, 7, false, false, true,  false, 0xF, 0, 1, 2, 3), // uint8 scaled
		packAttrFlags(0, 7, true,  true,  true,  false, 0xF, 0, 1, 2, 3), // sint16 scaled
		packAttrFlags(2, 0, false, false, false, false, 0x7, 0, 1, 2, 5), // bswap32 float32 + const 1.0 in w
		packAttrFlags(1, 1, false, true,  false, false, 0x3, 0, 1, 4, 5), // bswap16 float16 + const 0,1
	};

	for (uint32_t a = 0; a < 32; a++)
	{
		vtxBufs[a] = vk.createBuffer(kTotalVerts * 16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	}

	auto fillVtxBufsForPass = [&](uint32_t pass) {
		for (uint32_t a = 0; a < 32; a++)
		{
			uint32_t flags = kTestFlags[(a + pass * 3) % kTestFlags.size()];
			uint32_t endian = flags & 3u;
			uint32_t mode = (flags >> 2) & 7u;
			uint32_t* p = (uint32_t*)vtxBufs[a].mapped;
			for (uint32_t v = 0; v < kTotalVerts; v++)
			{
				for (uint32_t c = 0; c < 4; c++)
				{
					float fv = -0.75f + 0.11f * (float)v + 0.23f * (float)c + 0.03f * (float)(a & 7);
					uint32_t raw = 0;
					if (mode == 0)
					{
						raw = floatToBits(fv);
						if (endian == 2)
							raw = ((raw >> 24) & 0xFFu) | ((raw >> 8) & 0xFF00u) | ((raw << 8) & 0xFF0000u) | ((raw << 24) & 0xFF000000u);
					}
					else if (mode == 1)
					{
						uint16_t h = floatToHalf(fv);
						raw = (endian == 1) ? (((h >> 8) & 0xFFu) | ((h & 0xFFu) << 8)) : (uint32_t)h;
					}
					else if (mode == 2 || mode == 3)
					{
						raw = (uint32_t)((v * 29 + c * 53 + a * 17 + 31) & 0xFFu);
					}
					else if (mode == 4 || mode == 5)
					{
						raw = (uint32_t)((v * 4099 + c * 9127 + a * 1331 + 500) & 0xFFFFu);
					}
					else if (mode == 6)
					{
						uint32_t x10 = (v * 97 + a * 31 + 123) & 0x3FFu;
						uint32_t y10 = (v * 131 + a * 47 + 456) & 0x3FFu;
						uint32_t z10 = (v * 173 + a * 71 + 789) & 0x3FFu;
						uint32_t w2 = (v + a) & 3u;
						raw = x10 | (y10 << 10) | (z10 << 20) | (w2 << 30);
					}
					else
					{
						raw = (uint32_t)((v * 7 + c * 3 + a) & 0xFFu);
					}
					p[v * 4 + c] = raw;
				}
			}
		}
	};

	// Streamout SSBO + VS capture SSBO
	static constexpr uint32_t kStreamoutBytes = 65536;
	auto streamoutBuf = vk.createBuffer(kStreamoutBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	static constexpr uint32_t kVsCaptureBytes = 65536;
	auto vsCapBuf = vk.createBuffer(kVsCaptureBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

	// PS Render Targets: 8 x (8x8 RGBA32F) + 1 x (8x8 D32F) + staging readback
	static constexpr uint32_t kRTW = 8, kRTH = 8;
	struct RTImg
	{
		VkImage img = VK_NULL_HANDLE;
		VkDeviceMemory mem = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
	};
	auto createRT = [&](VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) -> RTImg {
		RTImg r{};
		VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		ici.imageType = VK_IMAGE_TYPE_2D;
		ici.format = fmt;
		ici.extent = { kRTW, kRTH, 1 };
		ici.mipLevels = 1;
		ici.arrayLayers = 1;
		ici.samples = VK_SAMPLE_COUNT_1_BIT;
		ici.tiling = VK_IMAGE_TILING_OPTIMAL;
		ici.usage = usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VKC(vkCreateImage(vk.dev, &ici, nullptr, &r.img));
		VkMemoryRequirements req{};
		vkGetImageMemoryRequirements(vk.dev, r.img, &req);
		VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
		ai.allocationSize = req.size;
		ai.memoryTypeIndex = vk.findMemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		VKC(vkAllocateMemory(vk.dev, &ai, nullptr, &r.mem));
		VKC(vkBindImageMemory(vk.dev, r.img, r.mem, 0));
		VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		vci.image = r.img;
		vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vci.format = fmt;
		vci.subresourceRange = { aspect, 0, 1, 0, 1 };
		VKC(vkCreateImageView(vk.dev, &vci, nullptr, &r.view));
		return r;
	};
	std::array<RTImg, 8> colorRTs{};
	for (uint32_t i = 0; i < 8; i++)
		colorRTs[i] = createRT(VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
	RTImg depthRT = createRT(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
	auto psReadbackBuf = vk.createBuffer(8 * kRTW * kRTH * 16 + kRTW * kRTH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

	// Helper: fill uboBuf deterministically + patch known Cemu uniform fields
	auto fillUboForShader = [&](const ShaderMeta& m, uint32_t pass) {
		float* fp = (float*)uboBuf.mapped;
		uint32_t* up = (uint32_t*)uboBuf.mapped;
		for (uint32_t i = 0; i < kUboBytes / 4; i++)
		{
			uint32_t h = (i * 2654435761u) ^ (pass * 1597334677u) ^ 0x13579BDFu;
			float v = ((float)(h & 0xFFFFu) / 32767.5f) - 1.0f;
			if (std::fabs(v) < 0.08f) v = (v >= 0.0f) ? 0.21f : -0.21f;
			fp[i] = v * 1.4f;
		}
		if (m.locWS >= 0)
		{
			float* p = fp + (m.locWS / 4);
			p[0] = 1.0f; p[1] = 1.0f; p[2] = 0.0f; p[3] = 0.0f;
		}
		if (m.locZ >= 0)
		{
			float* p = fp + (m.locZ / 4);
			p[0] = (pass == 0) ? 0.5f : 1.0f;
			p[1] = (pass == 0) ? 1.0f : 0.0f;
		}
		if (m.locAttr >= 0 && m.attrCnt > 0)
		{
			uint32_t* p = up + (m.locAttr / 4);
			for (uint32_t a = 0; a < m.attrCnt; a++)
				p[a] = kTestFlags[(a + pass * 3) % kTestFlags.size()];
		}
		if (m.locAlphaRef >= 0)
			fp[m.locAlphaRef / 4] = 0.35f;
		if (m.locAlphaFunc >= 0)
			up[m.locAlphaFunc / 4] = 4u; // GT
		if (m.locPtSz >= 0)
			fp[m.locPtSz / 4] = 3.5f;
		if (m.locFragCoord >= 0)
		{
			float* p = fp + (m.locFragCoord / 4);
			p[0] = 1.0f; p[1] = 1.0f; p[2] = 0.0f; p[3] = 0.0f;
		}
		if (m.locVpi >= 0)
			((int32_t*)up)[m.locVpi / 4] = (int32_t)kNumVerts;
		for (int i = 0; i < 4; i++)
		{
			if (m.locSb[i] >= 0)
				up[m.locSb[i] / 4] = (uint32_t)(i * 1024);
		}
		if (m.locSbEn >= 0)
			up[m.locSbEn / 4] = 1u;
	};

	// Shared descriptor set layout for GS capture SSBO (set 1, binding 0)
	VkDescriptorSetLayout gsCapDsl = VK_NULL_HANDLE;
	VkDescriptorSet gsCapDs = VK_NULL_HANDLE;
	{
		VkDescriptorSetLayoutBinding b{ 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_GEOMETRY_BIT, nullptr };
		VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		ci.bindingCount = 1; ci.pBindings = &b;
		VKC(vkCreateDescriptorSetLayout(vk.dev, &ci, nullptr, &gsCapDsl));
		VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		ai.descriptorPool = vk.descPool; ai.descriptorSetCount = 1; ai.pSetLayouts = &gsCapDsl;
		VKC(vkAllocateDescriptorSets(vk.dev, &ai, &gsCapDs));
		VkDescriptorBufferInfo bi{ vsCapBuf.buf, 0, kVsCaptureBytes };
		VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		w.dstSet = gsCapDs; w.dstBinding = 0; w.descriptorCount = 1;
		w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo = &bi;
		vkUpdateDescriptorSets(vk.dev, 1, &w, 0, nullptr);
	}
	VkDescriptorSetLayout emptyDsl = VK_NULL_HANDLE;
	{
		VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		VKC(vkCreateDescriptorSetLayout(vk.dev, &ci, nullptr, &emptyDsl));
	}

	auto buildStageDslAndDs = [&](const ReflectedMod& m, int32_t ufBind, VkShaderStageFlagBits stage, VkDescriptorSetLayout& outDsl, VkDescriptorSet& outDs) {
		std::vector<VkDescriptorSetLayoutBinding> dbs;
		for (const auto& b : m.bindings)
			dbs.push_back({ b.binding, b.type, 1, (VkShaderStageFlags)stage, nullptr });
		VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		ci.bindingCount = (uint32_t)dbs.size();
		ci.pBindings = dbs.empty() ? nullptr : dbs.data();
		VKC(vkCreateDescriptorSetLayout(vk.dev, &ci, nullptr, &outDsl));

		VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		ai.descriptorPool = vk.descPool; ai.descriptorSetCount = 1; ai.pSetLayouts = &outDsl;
		VKC(vkAllocateDescriptorSets(vk.dev, &ai, &outDs));

		std::vector<VkWriteDescriptorSet> writes;
		std::vector<VkDescriptorBufferInfo> bufInfos;
		std::vector<VkDescriptorImageInfo> imgInfos;
		bufInfos.reserve(m.bindings.size());
		imgInfos.reserve(m.bindings.size());

		uint32_t cbankIdx = 0;
		for (const auto& b : m.bindings)
		{
			VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
			w.dstSet = outDs;
			w.dstBinding = b.binding;
			w.descriptorCount = 1;
			w.descriptorType = b.type;
			if (b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
			{
				VkBuffer bb = ((int32_t)b.binding == ufBind) ? uboBuf.buf : cbankBufs[(cbankIdx++) & 15u].buf;
				bufInfos.push_back({ bb, 0, kUboBytes });
				w.pBufferInfo = &bufInfos.back();
			}
			else if (b.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
			{
				bufInfos.push_back({ streamoutBuf.buf, 0, kStreamoutBytes });
				w.pBufferInfo = &bufInfos.back();
			}
			else
			{
				const auto& t = pickTex(b);
				imgInfos.push_back({ t.sampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
				w.pImageInfo = &imgInfos.back();
			}
			writes.push_back(w);
		}
		if (!writes.empty())
			vkUpdateDescriptorSets(vk.dev, (uint32_t)writes.size(), writes.data(), 0, nullptr);
	};

	uint32_t vsTested = 0, vsPass = 0, vsFail = 0;
	uint32_t psTested = 0, psPass = 0, psFail = 0;
	uint32_t skipped = 0;
	uint32_t printedFails = 0;

	for (size_t idx = 0; idx < metas.size(); idx++)
	{
		const auto& meta = metas[idx];
		std::vector<uint32_t> refCode, newCode;
		if (!loadFileU32(dir + "/ref/" + meta.name + ".spv", refCode) ||
			!loadFileU32(dir + "/new/" + meta.name + ".spv", newCode))
		{
			skipped++;
			continue;
		}
		ReflectedMod refM = reflectSpv(refCode, meta.type == 0);
		ReflectedMod newM = reflectSpv(newCode, meta.type == 0);

		if (meta.type == 0)
		{
			// ===== VERTEX SHADER ORACLE =====
			// Build union of output locations declared by ref or new
			std::vector<uint32_t> outLocs;
			{
				std::set<uint32_t> u = refM.outLocs;
				u.insert(newM.outLocs.begin(), newM.outLocs.end());
				outLocs.assign(u.begin(), u.end());
			}
			// Generate capture GS
			std::ostringstream gsSrc;
			gsSrc << "#version 450\n"
				  << "layout(points) in;\n"
				  << "layout(points, max_vertices = 1) out;\n"
				  << "layout(set = 1, binding = 0, std430) buffer OutBuf { vec4 data[]; };\n";
			for (uint32_t l : outLocs)
				gsSrc << "layout(location = " << l << ") in vec4 vin_" << l << "[];\n";
			uint32_t stride = 2u + (uint32_t)outLocs.size();
			gsSrc << "void main() {\n"
				  << "  uint base = uint(gl_PrimitiveIDIn) * " << stride << "u;\n"
				  << "  data[base + 0u] = gl_in[0].gl_Position;\n"
				  << "  data[base + 1u] = vec4(" << ((refM.writesPointSize || newM.writesPointSize) ? "gl_in[0].gl_PointSize" : "0.0") << ", 0.0, 0.0, 0.0);\n";
			for (size_t k = 0; k < outLocs.size(); k++)
				gsSrc << "  data[base + " << (2 + k) << "u] = vin_" << outLocs[k] << "[0];\n";
			gsSrc << "}\n";
			std::vector<uint32_t> gsSpv = compileGlsl(gsSrc.str(), EShLangGeometry);

			VkShaderModule gsMod = VK_NULL_HANDLE;
			{
				VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
				ci.codeSize = gsSpv.size() * 4; ci.pCode = gsSpv.data();
				VKC(vkCreateShaderModule(vk.dev, &ci, nullptr, &gsMod));
			}

			auto runVs = [&](const ReflectedMod& m, uint32_t pass, std::vector<float>& outVecs, std::vector<uint32_t>& outSo) {
				fillUboForShader(meta, pass);
				fillVtxBufsForPass(pass);
				memset(vsCapBuf.mapped, 0xCC, kTotalVerts * stride * 16);
				memset(streamoutBuf.mapped, 0xEE, kStreamoutBytes);

				VkDescriptorSetLayout vsDsl = VK_NULL_HANDLE;
				VkDescriptorSet vsDs = VK_NULL_HANDLE;
				buildStageDslAndDs(m, meta.ufBind, VK_SHADER_STAGE_VERTEX_BIT, vsDsl, vsDs);

				VkDescriptorSetLayout setLayouts[2] = { vsDsl, gsCapDsl };
				VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
				plci.setLayoutCount = 2; plci.pSetLayouts = setLayouts;
				VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
				VKC(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &pipeLayout));

				VkShaderModule vsMod = VK_NULL_HANDLE;
				{
					VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
					ci.codeSize = m.code.size() * 4; ci.pCode = m.code.data();
					VKC(vkCreateShaderModule(vk.dev, &ci, nullptr, &vsMod));
				}

				VkPipelineShaderStageCreateInfo stages[2]{};
				stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
				stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vsMod; stages[0].pName = "main";
				stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
				stages[1].stage = VK_SHADER_STAGE_GEOMETRY_BIT; stages[1].module = gsMod; stages[1].pName = "main";

				std::vector<VkVertexInputBindingDescription> vbs;
				std::vector<VkVertexInputAttributeDescription> vas;
				std::vector<VkBuffer> bindBufs;
				std::vector<VkDeviceSize> bindOffs;
				for (uint32_t l : m.inLocs)
				{
					uint32_t bi = (uint32_t)vbs.size();
					vbs.push_back({ bi, 16, VK_VERTEX_INPUT_RATE_VERTEX });
					vas.push_back({ l, bi, VK_FORMAT_R32G32B32A32_UINT, 0 });
					bindBufs.push_back(vtxBufs[l & 31u].buf);
					bindOffs.push_back(0);
				}
				VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
				vi.vertexBindingDescriptionCount = (uint32_t)vbs.size();
				vi.pVertexBindingDescriptions = vbs.empty() ? nullptr : vbs.data();
				vi.vertexAttributeDescriptionCount = (uint32_t)vas.size();
				vi.pVertexAttributeDescriptions = vas.empty() ? nullptr : vas.data();

				VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
				ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
				VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
				vp.viewportCount = 1; vp.scissorCount = 1;
				VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
				rs.rasterizerDiscardEnable = VK_TRUE; rs.lineWidth = 1.0f;
				VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
				ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
				VkDynamicState dyns[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
				VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
				dy.dynamicStateCount = 2; dy.pDynamicStates = dyns;
				VkPipelineRenderingCreateInfo rc{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };

				VkGraphicsPipelineCreateInfo pci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
				pci.pNext = &rc;
				pci.stageCount = 2; pci.pStages = stages;
				pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
				pci.pViewportState = &vp; pci.pRasterizationState = &rs;
				pci.pMultisampleState = &ms; pci.pDynamicState = &dy;
				pci.layout = pipeLayout;

				VkPipeline pipe = VK_NULL_HANDLE;
				VKC(vkCreateGraphicsPipelines(vk.dev, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe));

				VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
				cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
				VKC(vkResetCommandBuffer(vk.cmd, 0));
				VKC(vkBeginCommandBuffer(vk.cmd, &cbi));

				VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
				ri.renderArea = { {0, 0}, {kRTW, kRTH} };
				ri.layerCount = 1;
				vkCmdBeginRendering(vk.cmd, &ri);
				VkViewport viewport{ 0, 0, (float)kRTW, (float)kRTH, 0.0f, 1.0f };
				VkRect2D scissor{ {0, 0}, {kRTW, kRTH} };
				vkCmdSetViewport(vk.cmd, 0, 1, &viewport);
				vkCmdSetScissor(vk.cmd, 0, 1, &scissor);
				vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
				VkDescriptorSet sets[2] = { vsDs, gsCapDs };
				vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 2, sets, 0, nullptr);
				if (!bindBufs.empty())
					vkCmdBindVertexBuffers(vk.cmd, 0, (uint32_t)bindBufs.size(), bindBufs.data(), bindOffs.data());
				vkCmdDraw(vk.cmd, kNumVerts, kNumInst, 0, 0);
				vkCmdEndRendering(vk.cmd);

				VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
				mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
				mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
				vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT,
					VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);

				VKC(vkEndCommandBuffer(vk.cmd));
				vk.submitAndWait();

				outVecs.resize(kTotalVerts * stride * 4);
				memcpy(outVecs.data(), vsCapBuf.mapped, outVecs.size() * sizeof(float));
				if (m.hasStreamout)
				{
					outSo.resize(kStreamoutBytes / 4);
					memcpy(outSo.data(), streamoutBuf.mapped, kStreamoutBytes);
				}

				vkDestroyPipeline(vk.dev, pipe, nullptr);
				vkDestroyShaderModule(vk.dev, vsMod, nullptr);
				vkDestroyPipelineLayout(vk.dev, pipeLayout, nullptr);
				vkFreeDescriptorSets(vk.dev, vk.descPool, 1, &vsDs);
				vkDestroyDescriptorSetLayout(vk.dev, vsDsl, nullptr);
			};

			bool ok = true;
			std::string failInfo;
			for (uint32_t pass = 0; pass < 2 && ok; pass++)
			{
				std::vector<float> refOut, newOut;
				std::vector<uint32_t> refSo, newSo;
				runVs(refM, pass, refOut, refSo);
				runVs(newM, pass, newOut, newSo);
				uint32_t badCount = 0;
				float maxDiff = 0.0f;
				std::string firstDetail;
				for (uint32_t v = 0; v < kTotalVerts; v++)
				{
					for (uint32_t sIdx = 0; sIdx < stride; sIdx++)
					{
						for (uint32_t c = 0; c < 4; c++)
						{
							size_t off = (v * stride + sIdx) * 4 + c;
							float ra = refOut[off], nb = newOut[off];
							if (!floatsClose(ra, nb))
							{
								badCount++;
								float d = std::fabs(ra - nb);
								if (d > maxDiff) maxDiff = d;
								if (firstDetail.empty())
								{
									const char* slotName = (sIdx == 0) ? "gl_Position" : (sIdx == 1 ? "gl_PointSize" : "varying");
									int locVal = (sIdx >= 2) ? (int)outLocs[sIdx - 2] : -1;
									char buf[256];
									snprintf(buf, sizeof(buf), "pass=%u v=%u %s(loc=%d).%c ref=%g(0x%08x) new=%g(0x%08x)",
										pass, v, slotName, locVal, "xyzw"[c], ra, floatToBits(ra), nb, floatToBits(nb));
									firstDetail = buf;
								}
							}
						}
					}
				}
				if (refSo.size() == newSo.size() && !refSo.empty())
				{
					for (size_t i = 0; i < refSo.size(); i++)
					{
						if (refSo[i] != newSo[i])
						{
							float ra, nb;
							memcpy(&ra, &refSo[i], 4);
							memcpy(&nb, &newSo[i], 4);
							if (!floatsClose(ra, nb))
							{
								badCount++;
								if (firstDetail.empty())
								{
									char buf[256];
									snprintf(buf, sizeof(buf), "pass=%u streamout[%zu] ref=0x%08x(%g) new=0x%08x(%g)",
										pass, i, refSo[i], ra, newSo[i], nb);
									firstDetail = buf;
								}
							}
						}
					}
				}
				if (badCount > 0)
				{
					ok = false;
					failInfo = firstDetail + " (total_bad=" + std::to_string(badCount) + ", maxDiff=" + std::to_string(maxDiff) + ")";
				}
			}

			vkDestroyShaderModule(vk.dev, gsMod, nullptr);
			vsTested++;
			if (ok) vsPass++;
			else
			{
				vsFail++;
				if (printedFails++ < 40)
					printf("VS MISMATCH #%u %s: %s\n", vsFail, meta.name.c_str(), failInfo.c_str());
			}
		}
		else
		{
			// ===== PIXEL SHADER ORACLE =====
			// Skip integer output PS if any (we only render RGBA32F)
			bool hasIntOut = false;
			for (const auto& [loc, isI] : refM.outIsInt)
				if (isI) hasIntOut = true;
			if (hasIntOut)
			{
				skipped++;
				continue;
			}
			std::vector<uint32_t> inLocs;
			{
				std::set<uint32_t> u = refM.inLocs;
				u.insert(newM.inLocs.begin(), newM.inLocs.end());
				inLocs.assign(u.begin(), u.end());
			}
			uint32_t numOut = 1;
			for (uint32_t l : refM.outLocs) numOut = std::max(numOut, l + 1);
			for (uint32_t l : newM.outLocs) numOut = std::max(numOut, l + 1);
			if (numOut > 8) numOut = 8;

			// Generate full-screen triangle VS feeding varied deterministic values to all PS input locations
			std::ostringstream vsSrc;
			vsSrc << "#version 450\n";
			for (uint32_t l : inLocs)
				vsSrc << "layout(location = " << l << ") out vec4 vout_" << l << ";\n";
			vsSrc << "void main() {\n"
				  << "  vec2 pos = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0, (gl_VertexIndex == 2) ? 3.0 : -1.0);\n"
				  << "  gl_Position = vec4(pos, 0.25 + 0.1 * float(gl_VertexIndex), 1.0);\n"
				  << "  vec2 uv = pos * 0.5 + 0.5;\n";
			for (uint32_t l : inLocs)
			{
				float a = 0.13f * (float)(l + 1);
				float b = -0.37f + 0.09f * (float)l;
				vsSrc << "  vout_" << l << " = vec4("
					  << "uv.x * 1.4 - 0.3 + " << a << ", "
					  << "uv.y * 1.3 + " << b << ", "
					  << "(uv.x - uv.y) * 0.9 + " << (0.2f + 0.05f * l) << ", "
					  << "0.15 + 0.7 * (uv.x * 0.6 + uv.y * 0.4));\n";
			}
			vsSrc << "}\n";
			std::vector<uint32_t> vsSpv = compileGlsl(vsSrc.str(), EShLangVertex);
			VkShaderModule vsMod = VK_NULL_HANDLE;
			{
				VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
				ci.codeSize = vsSpv.size() * 4; ci.pCode = vsSpv.data();
				VKC(vkCreateShaderModule(vk.dev, &ci, nullptr, &vsMod));
			}

			auto runPs = [&](const ReflectedMod& m, uint32_t numPasses, std::vector<std::vector<float>>& outColors, std::vector<std::vector<float>>& outDepths) {
				outColors.resize(numPasses);
				outDepths.resize(numPasses);

				VkDescriptorSetLayout psDsl = VK_NULL_HANDLE;
				VkDescriptorSet psDs = VK_NULL_HANDLE;
				buildStageDslAndDs(m, meta.ufBind, VK_SHADER_STAGE_FRAGMENT_BIT, psDsl, psDs);

				VkDescriptorSetLayout setLayouts[2] = { emptyDsl, psDsl };
				VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
				plci.setLayoutCount = 2; plci.pSetLayouts = setLayouts;
				VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
				VKC(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &pipeLayout));

				VkShaderModule psMod = VK_NULL_HANDLE;
				{
					VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
					ci.codeSize = m.code.size() * 4; ci.pCode = m.code.data();
					VKC(vkCreateShaderModule(vk.dev, &ci, nullptr, &psMod));
				}

				VkPipelineShaderStageCreateInfo stages[2]{};
				stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
				stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = vsMod; stages[0].pName = "main";
				stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
				stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = psMod; stages[1].pName = "main";

				VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
				VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
				ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
				VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
				vp.viewportCount = 1; vp.scissorCount = 1;
				VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
				rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
				VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
				ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
				VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
				ds.depthTestEnable = VK_TRUE; ds.depthWriteEnable = VK_TRUE; ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;

				std::array<VkFormat, 8> fmts{};
				std::array<VkPipelineColorBlendAttachmentState, 8> blends{};
				for (uint32_t i = 0; i < numOut; i++)
				{
					fmts[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
					blends[i].colorWriteMask = 0xF;
				}
				VkPipelineColorBlendStateCreateInfo bl{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
				bl.attachmentCount = numOut; bl.pAttachments = blends.data();

				VkDynamicState dyns[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
				VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
				dy.dynamicStateCount = 2; dy.pDynamicStates = dyns;

				VkPipelineRenderingCreateInfo rc{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
				rc.colorAttachmentCount = numOut;
				rc.pColorAttachmentFormats = fmts.data();
				rc.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;

				VkGraphicsPipelineCreateInfo pci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
				pci.pNext = &rc;
				pci.stageCount = 2; pci.pStages = stages;
				pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
				pci.pViewportState = &vp; pci.pRasterizationState = &rs;
				pci.pMultisampleState = &ms; pci.pDepthStencilState = &ds;
				pci.pColorBlendState = &bl; pci.pDynamicState = &dy;
				pci.layout = pipeLayout;

				VkPipeline pipe = VK_NULL_HANDLE;
				VKC(vkCreateGraphicsPipelines(vk.dev, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe));

				for (uint32_t passIdx = 0; passIdx < numPasses; passIdx++)
				{
				fillUboForShader(meta, passIdx);
				if (meta.locAlphaFunc >= 0)
					((uint32_t*)uboBuf.mapped)[meta.locAlphaFunc / 4] = passIdx & 7u;

				VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
				cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
				VKC(vkResetCommandBuffer(vk.cmd, 0));
				VKC(vkBeginCommandBuffer(vk.cmd, &cbi));

				// Transition color + depth RTs to attachment optimal
				std::vector<VkImageMemoryBarrier> bars;
				for (uint32_t i = 0; i < numOut; i++)
				{
					VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
					b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
					b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					b.image = colorRTs[i].img;
					b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
					b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
					bars.push_back(b);
				}
				{
					VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
					b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
					b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					b.image = depthRT.img;
					b.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
					b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
					bars.push_back(b);
				}
				vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
					VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
					0, 0, nullptr, 0, nullptr, (uint32_t)bars.size(), bars.data());

				std::array<VkRenderingAttachmentInfo, 8> colAtts{};
				for (uint32_t i = 0; i < numOut; i++)
				{
					colAtts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
					colAtts[i].imageView = colorRTs[i].view;
					colAtts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
					colAtts[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
					colAtts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
					colAtts[i].clearValue.color.float32[0] = -999.0f;
					colAtts[i].clearValue.color.float32[1] = -999.0f;
					colAtts[i].clearValue.color.float32[2] = -999.0f;
					colAtts[i].clearValue.color.float32[3] = -999.0f;
				}
				VkRenderingAttachmentInfo depAtt{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
				depAtt.imageView = depthRT.view;
				depAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
				depAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
				depAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
				depAtt.clearValue.depthStencil.depth = 0.5f;

				VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
				ri.renderArea = { {0, 0}, {kRTW, kRTH} };
				ri.layerCount = 1;
				ri.colorAttachmentCount = numOut;
				ri.pColorAttachments = colAtts.data();
				ri.pDepthAttachment = &depAtt;

				vkCmdBeginRendering(vk.cmd, &ri);
				VkViewport viewport{ 0, 0, (float)kRTW, (float)kRTH, 0.0f, 1.0f };
				VkRect2D scissor{ {0, 0}, {kRTW, kRTH} };
				vkCmdSetViewport(vk.cmd, 0, 1, &viewport);
				vkCmdSetScissor(vk.cmd, 0, 1, &scissor);
				vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
				vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 1, 1, &psDs, 0, nullptr);
				vkCmdDraw(vk.cmd, 3, 1, 0, 0);
				vkCmdEndRendering(vk.cmd);

				// Transition to TRANSFER_SRC and copy to readback buffer
				bars.clear();
				for (uint32_t i = 0; i < numOut; i++)
				{
					VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
					b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
					b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
					b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					b.image = colorRTs[i].img;
					b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
					b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
					b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
					bars.push_back(b);
				}
				{
					VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
					b.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
					b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
					b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					b.image = depthRT.img;
					b.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
					b.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
					b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
					bars.push_back(b);
				}
				vkCmdPipelineBarrier(vk.cmd,
					VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
					VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, (uint32_t)bars.size(), bars.data());

				VkDeviceSize off = 0;
				for (uint32_t i = 0; i < numOut; i++)
				{
					VkBufferImageCopy reg{};
					reg.bufferOffset = off;
					reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
					reg.imageExtent = { kRTW, kRTH, 1 };
					vkCmdCopyImageToBuffer(vk.cmd, colorRTs[i].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, psReadbackBuf.buf, 1, &reg);
					off += kRTW * kRTH * 16;
				}
				{
					VkBufferImageCopy reg{};
					reg.bufferOffset = off;
					reg.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
					reg.imageExtent = { kRTW, kRTH, 1 };
					vkCmdCopyImageToBuffer(vk.cmd, depthRT.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, psReadbackBuf.buf, 1, &reg);
				}

				VKC(vkEndCommandBuffer(vk.cmd));
				vk.submitAndWait();

				outColors[passIdx].resize(numOut * kRTW * kRTH * 4);
				memcpy(outColors[passIdx].data(), psReadbackBuf.mapped, outColors[passIdx].size() * sizeof(float));
				outDepths[passIdx].resize(kRTW * kRTH);
				memcpy(outDepths[passIdx].data(), (const uint8_t*)psReadbackBuf.mapped + numOut * kRTW * kRTH * 16, outDepths[passIdx].size() * sizeof(float));
				}

				vkDestroyPipeline(vk.dev, pipe, nullptr);
				vkDestroyShaderModule(vk.dev, psMod, nullptr);
				vkDestroyPipelineLayout(vk.dev, pipeLayout, nullptr);
				vkFreeDescriptorSets(vk.dev, vk.descPool, 1, &psDs);
				vkDestroyDescriptorSetLayout(vk.dev, psDsl, nullptr);
			};

			const uint32_t numPsPasses = (meta.locAlphaFunc >= 0) ? 8u : 1u;
			std::vector<std::vector<float>> refCols, newCols, refDeps, newDeps;
			runPs(refM, numPsPasses, refCols, refDeps);
			runPs(newM, numPsPasses, newCols, newDeps);

			uint32_t badCount = 0;
			float maxDiff = 0.0f;
			std::string firstDetail;
			for (uint32_t passIdx = 0; passIdx < numPsPasses; passIdx++)
			{
				const auto& refCol = refCols[passIdx];
				const auto& newCol = newCols[passIdx];
				const auto& refDep = refDeps[passIdx];
				const auto& newDep = newDeps[passIdx];
				for (uint32_t rt = 0; rt < numOut; rt++)
				{
					if (!refM.outLocs.count(rt) && !newM.outLocs.count(rt))
						continue;
					for (uint32_t p = 0; p < kRTW * kRTH; p++)
					{
						for (uint32_t c = 0; c < 4; c++)
						{
							size_t off = (rt * kRTW * kRTH + p) * 4 + c;
							float ra = refCol[off], nb = newCol[off];
							if (!floatsClose(ra, nb))
							{
								badCount++;
								float d = std::fabs(ra - nb);
								if (d > maxDiff) maxDiff = d;
								if (firstDetail.empty())
								{
									char buf[256];
									snprintf(buf, sizeof(buf), "af=%u rt=%u px=(%u,%u).%c ref=%g(0x%08x) new=%g(0x%08x)",
										passIdx, rt, p % kRTW, p / kRTW, "rgba"[c], ra, floatToBits(ra), nb, floatToBits(nb));
									firstDetail = buf;
								}
							}
						}
					}
				}
				for (uint32_t p = 0; p < kRTW * kRTH; p++)
				{
					if (!floatsClose(refDep[p], newDep[p]))
					{
						badCount++;
						float d = std::fabs(refDep[p] - newDep[p]);
						if (d > maxDiff) maxDiff = d;
						if (firstDetail.empty())
						{
							char buf[256];
							snprintf(buf, sizeof(buf), "af=%u depth px=(%u,%u) ref=%g new=%g",
								passIdx, p % kRTW, p / kRTW, refDep[p], newDep[p]);
							firstDetail = buf;
						}
					}
				}
			}

			vkDestroyShaderModule(vk.dev, vsMod, nullptr);
			psTested++;
			if (badCount == 0) psPass++;
			else
			{
				psFail++;
				if (printedFails++ < 40)
					printf("PS MISMATCH #%u %s: %s (total_bad=%u, maxDiff=%g)\n",
						psFail, meta.name.c_str(), firstDetail.c_str(), badCount, maxDiff);
			}
		}

		if (((idx + 1) % 400) == 0)
		{
			printf("Progress: %zu/%zu | VS pass=%u fail=%u | PS pass=%u fail=%u\n",
				idx + 1, metas.size(), vsPass, vsFail, psPass, psFail);
			fflush(stdout);
		}
	}

	printf("\n=== GPU DIFFERENTIAL ORACLE SUMMARY ===\n");
	printf("VS: tested=%u pass=%u fail=%u\n", vsTested, vsPass, vsFail);
	printf("PS: tested=%u pass=%u fail=%u\n", psTested, psPass, psFail);
	printf("Skipped: %u\n", skipped);
	fflush(stdout);
	std::_Exit((vsFail > 0 || psFail > 0) ? 2 : 0);
}
