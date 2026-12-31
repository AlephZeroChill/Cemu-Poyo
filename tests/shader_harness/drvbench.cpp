// CPU-only driver compile timing: monolithic pipelines vs GPL libraries + fast link vs unlinked shader objects. No queue submission.
#undef VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static double us()
{
	return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s -> %d\n", #x, r_); exit(1); } } while (0)

struct Mod
{
	std::vector<uint32_t> code;
	std::vector<VkDescriptorSetLayoutBinding> b;
	uint32_t set = 0;
	std::vector<uint32_t> inLoc;
	std::map<uint32_t, VkFormat> outs;
	bool push = false;
	VkShaderStageFlagBits stage;
	VkDescriptorSetLayout dsl;
};

static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static PFN_vkCreateShadersEXT pCreateShaders;
static PFN_vkDestroyShaderEXT pDestroyShader;
static PFN_vkGetPipelineExecutablePropertiesKHR pExecProps;
static PFN_vkGetPipelineExecutableStatisticsKHR pExecStats;

static void reflect(Mod& m)
{
	const uint32_t* w = m.code.data();
	size_t n = m.code.size();
	struct T { uint32_t op = 0, a = 0, b = 0; };
	std::unordered_map<uint32_t, T> ty;
	std::unordered_map<uint32_t, uint32_t> set, bind, loc;
	std::unordered_set<uint32_t> bb;
	std::vector<std::array<uint32_t, 3>> vars;
	for (size_t i = 5; i < n;)
	{
		uint32_t op = w[i] & 0xFFFF, len = w[i] >> 16;
		if (!len)
			break;
		if (op == 71)
		{
			uint32_t d = w[i + 2];
			if (d == 34) set[w[i + 1]] = w[i + 3];
			else if (d == 33) bind[w[i + 1]] = w[i + 3];
			else if (d == 30) loc[w[i + 1]] = w[i + 3];
			else if (d == 3) bb.insert(w[i + 1]);
		}
		else if (op == 32) ty[w[i + 1]] = { 32, w[i + 3], w[i + 2] };
		else if (op == 28 || op == 29 || op == 27 || op == 23) ty[w[i + 1]] = { op, w[i + 2], 0 };
		else if (op == 25 || op == 26 || op == 30 || op == 22) ty[w[i + 1]] = { op, 0, 0 };
		else if (op == 21) ty[w[i + 1]] = { op, w[i + 3], 0 };
		else if (op == 59) vars.push_back({ w[i + 1], w[i + 2], w[i + 3] });
		i += len;
	}
	for (auto& v : vars)
	{
		uint32_t t = ty[v[0]].a, id = v[1], sc = v[2];
		if (sc == 9) m.push = true;
		if (sc == 1 && loc.count(id)) m.inLoc.push_back(loc[id]);
		if (sc == 3 && loc.count(id))
		{
			uint32_t e = t;
			while (ty[e].op == 23 || ty[e].op == 28) e = ty[e].a;
			m.outs[loc[id]] = ty[e].op == 22 ? VK_FORMAT_R8G8B8A8_UNORM : ty[e].a ? VK_FORMAT_R8G8B8A8_SINT : VK_FORMAT_R8G8B8A8_UINT;
		}
		if (sc == 2 || sc == 12 || sc == 0)
		{
			while (ty[t].op == 28 || ty[t].op == 29) t = ty[t].a;
			VkDescriptorType dt = sc == 12 || bb.count(t) ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : sc == 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : ty[t].op == 27 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
			m.set = set[id];
			m.b.push_back({ bind[id], dt, 1, (VkShaderStageFlags)m.stage, nullptr });
		}
	}
	std::sort(m.inLoc.begin(), m.inLoc.end());
}

static Mod load(const std::string& path, bool vs)
{
	Mod m;
	m.stage = vs ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
	std::ifstream f(path, std::ios::binary | std::ios::ate);
	if (!f)
	{
		fprintf(stderr, "missing %s\n", path.c_str());
		exit(1);
	}
	size_t n = f.tellg();
	m.code.resize(n / 4);
	f.seekg(0);
	f.read((char*)m.code.data(), n);
	reflect(m);
	VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, (uint32_t)m.b.size(), m.b.data() };
	VKC(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &m.dsl));
	return m;
}

static VkPushConstantRange pcr{ VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128 };

static VkPipelineLayout layout(const Mod* v, const Mod* p, bool indep)
{
	VkDescriptorSetLayout s[2] = { v ? v->dsl : VK_NULL_HANDLE, p ? p->dsl : VK_NULL_HANDLE };
	bool push = (v && v->push) || (p && p->push);
	VkPipelineLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, indep ? (VkPipelineLayoutCreateFlags)VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT : 0u, 2, s, 1, &pcr };
	(void)push;
	VkPipelineLayout l;
	VKC(vkCreatePipelineLayout(dev, &ci, nullptr, &l));
	return l;
}

struct State
{
	std::vector<VkVertexInputBindingDescription> vb;
	std::vector<VkVertexInputAttributeDescription> va;
	std::vector<VkFormat> cf;
	std::vector<VkPipelineColorBlendAttachmentState> cb;
	VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE };
	VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr };
	VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
	VkPipelineColorBlendStateCreateInfo bl{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	VkPipelineRenderingCreateInfo rc{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
	VkDynamicState dyn[4]{ VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS };
	VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 4, dyn };

	State(const Mod& v, const Mod& p)
	{
		for (uint32_t l : v.inLoc)
		{
			uint32_t i = (uint32_t)vb.size();
			vb.push_back({ i, 16, VK_VERTEX_INPUT_RATE_VERTEX });
			va.push_back({ l, i, VK_FORMAT_R32G32B32A32_UINT, 0 });
		}
		vi.vertexBindingDescriptionCount = vi.vertexAttributeDescriptionCount = (uint32_t)vb.size();
		vi.pVertexBindingDescriptions = vb.data();
		vi.pVertexAttributeDescriptions = va.data();
		uint32_t n = p.outs.empty() ? 0 : p.outs.rbegin()->first + 1;
		for (uint32_t i = 0; i < n; i++)
		{
			auto it = p.outs.find(i);
			cf.push_back(it == p.outs.end() ? VK_FORMAT_UNDEFINED : it->second);
			VkPipelineColorBlendAttachmentState a{};
			a.colorWriteMask = 0xF;
			if (it != p.outs.end() && it->second == VK_FORMAT_R8G8B8A8_UNORM)
			{
				a.blendEnable = VK_TRUE;
				a.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
				a.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
				a.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			}
			cb.push_back(a);
		}
		rs.lineWidth = 1;
		rs.depthBiasEnable = VK_TRUE;
		ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		ds.depthTestEnable = ds.depthWriteEnable = VK_TRUE;
		ds.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
		bl.attachmentCount = n;
		bl.pAttachments = cb.data();
		rc.colorAttachmentCount = n;
		rc.pColorAttachmentFormats = cf.data();
		rc.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
	}
};

static VkShaderModule mod(const Mod& m)
{
	VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, m.code.size() * 4, m.code.data() };
	VkShaderModule s;
	VKC(vkCreateShaderModule(dev, &ci, nullptr, &s));
	return s;
}

static VkPipelineShaderStageCreateInfo stg(const Mod& m, VkShaderModule s)
{
	return { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, m.stage, s, "main", nullptr };
}

static std::atomic<int> hits{ 0 };
static VkPipelineCache pcache = VK_NULL_HANDLE;
static bool lastHit;

static VkPipeline mono(const Mod& v, const Mod& p, State& s, VkPipelineLayout l, VkPipelineCreateFlags fl = 0)
{
	VkShaderModule a = mod(v), b = mod(p);
	VkPipelineShaderStageCreateInfo st[2] = { stg(v, a), stg(p, b) };
	VkPipelineCreationFeedback fb{}, sf[2]{};
	VkPipelineCreationFeedbackCreateInfo fc{ VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, &s.rc, &fb, 2, sf };
	VkGraphicsPipelineCreateInfo ci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &fc, fl, 2, st, &s.vi, &s.ia, nullptr, &s.vp, &s.rs, &s.ms, &s.ds, &s.bl, &s.dy, l };
	VkPipeline o;
	VKC(vkCreateGraphicsPipelines(dev, pcache, 1, &ci, nullptr, &o));
	lastHit = (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) != 0;
	if (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT)
		hits++;
	vkDestroyShaderModule(dev, a, nullptr);
	vkDestroyShaderModule(dev, b, nullptr);
	return o;
}

static VkPipeline lib(VkGraphicsPipelineLibraryFlagsEXT part, State& s, const Mod* m, VkPipelineLayout l, VkPipelineCreateFlags fl = 0)
{
	VkGraphicsPipelineLibraryCreateInfoEXT gl{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, &s.rc, part };
	VkGraphicsPipelineCreateInfo ci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &gl, VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | fl };
	VkShaderModule sm = VK_NULL_HANDLE;
	VkPipelineShaderStageCreateInfo st;
	if (m)
	{
		sm = mod(*m);
		st = stg(*m, sm);
		ci.stageCount = 1;
		ci.pStages = &st;
		ci.layout = l;
	}
	if (part & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT)
	{
		ci.pVertexInputState = &s.vi;
		ci.pInputAssemblyState = &s.ia;
	}
	if (part & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT)
	{
		ci.pViewportState = &s.vp;
		ci.pRasterizationState = &s.rs;
		ci.pDynamicState = &s.dy;
	}
	if (part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)
	{
		ci.pDepthStencilState = &s.ds;
		ci.pMultisampleState = &s.ms;
		ci.pDynamicState = &s.dy;
	}
	if (part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)
	{
		ci.pColorBlendState = &s.bl;
		ci.pMultisampleState = &s.ms;
		ci.pDynamicState = &s.dy;
	}
	VkPipeline o;
	VKC(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &o));
	if (sm)
		vkDestroyShaderModule(dev, sm, nullptr);
	return o;
}

static VkPipeline linkp(const VkPipeline* l4, VkPipelineLayout l, VkPipelineCreateFlags fl = 0)
{
	VkPipelineLibraryCreateInfoKHR li{ VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, l4 };
	VkGraphicsPipelineCreateInfo ci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &li, fl };
	ci.layout = l;
	VkPipeline o;
	VKC(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &o));
	return o;
}

static VkShaderEXT eso(const Mod& m, size_t* binSize = nullptr)
{
	(void)binSize;
	static VkDescriptorSetLayout empty = [] {
		VkDescriptorSetLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		VkDescriptorSetLayout d;
		VKC(vkCreateDescriptorSetLayout(dev, &ci, nullptr, &d));
		return d;
	}();
	VkDescriptorSetLayout s[2] = { empty, empty };
	s[m.stage == VK_SHADER_STAGE_VERTEX_BIT ? 0 : 1] = m.dsl;
	VkShaderCreateInfoEXT ci{ VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT, nullptr, 0, m.stage, m.stage == VK_SHADER_STAGE_VERTEX_BIT ? (VkShaderStageFlags)VK_SHADER_STAGE_FRAGMENT_BIT : 0u, VK_SHADER_CODE_TYPE_SPIRV_EXT, m.code.size() * 4, m.code.data(), "main", 2, s, 1, &pcr, nullptr };
	VkShaderEXT o;
	VKC(pCreateShaders(dev, 1, &ci, nullptr, &o));
	return o;
}

static std::map<std::string, double> stats(VkPipeline p)
{
	std::map<std::string, double> r;
	VkPipelineInfoKHR pi{ VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, nullptr, p };
	uint32_t n = 0;
	pExecProps(dev, &pi, &n, nullptr);
	std::vector<VkPipelineExecutablePropertiesKHR> e(n, { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR });
	pExecProps(dev, &pi, &n, e.data());
	for (uint32_t i = 0; i < n; i++)
	{
		VkPipelineExecutableInfoKHR ei{ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, nullptr, p, i };
		uint32_t m = 0;
		pExecStats(dev, &ei, &m, nullptr);
		std::vector<VkPipelineExecutableStatisticKHR> s(m, { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR });
		pExecStats(dev, &ei, &m, s.data());
		std::string st = e[i].stages & VK_SHADER_STAGE_VERTEX_BIT ? "V:" : e[i].stages & VK_SHADER_STAGE_FRAGMENT_BIT ? "P:" : "X:";
		for (auto& x : s)
			r[st + x.name] += x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR ? x.value.f64 : (double)x.value.u64;
	}
	return r;
}

int main(int argc, char** argv)
{
	if (argc < 8)
	{
		fprintf(stderr, "usage: %s <bench_dir> <out_dir> <max_pairs> <reps> <flags> <tags_csv> <suffix>\n", argv[0]);
		return 1;
	}
	const std::string B = argv[1], O = argv[2];
	const int maxPairs = atoi(argv[3]), reps = atoi(argv[4]);
	const bool doThreads = (atoi(argv[5]) & 1) != 0, esoOnly = (atoi(argv[5]) & 2) != 0;
	static std::string tl = argv[6];
	std::vector<const char*> tags;
	for (char* t = strtok(tl.data(), ","); t; t = strtok(nullptr, ","))
		tags.push_back(t);
	const std::string sfx = argv[7];

	VkApplicationInfo ai{ VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "bench", 1, "bench", 1, VK_API_VERSION_1_3 };
	VkInstanceCreateInfo ii{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &ai };
	VKC(vkCreateInstance(&ii, nullptr, &inst));
	uint32_t n = 8;
	VkPhysicalDevice pds[8];
	vkEnumeratePhysicalDevices(inst, &n, pds);
	VkPhysicalDeviceProperties pr{};
	for (uint32_t i = 0; i < n; i++)
	{
		vkGetPhysicalDeviceProperties(pds[i], &pr);
		if (pr.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)
		{
			pd = pds[i];
			break;
		}
	}
	printf("device: %s\n", pr.deviceName);
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR fe{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR };
	VkPhysicalDeviceShaderObjectFeaturesEXT fs{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT, &fe };
	VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT fg{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, &fs };
	VkPhysicalDeviceVulkan13Features f13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &fg };
	VkPhysicalDeviceVulkan12Features f12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13 };
	VkPhysicalDeviceVulkan11Features f11{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12 };
	VkPhysicalDeviceFeatures2 f{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11 };
	vkGetPhysicalDeviceFeatures2(pd, &f);
	f.features.robustBufferAccess = VK_FALSE;
	f13.robustImageAccess = VK_FALSE;
	float q = 1;
	VkDeviceQueueCreateInfo qi{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &q };
	const char* ex[] = { "VK_KHR_pipeline_library", "VK_EXT_graphics_pipeline_library", "VK_EXT_shader_object", "VK_KHR_pipeline_executable_properties" };
	VkDeviceCreateInfo di{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f, 0, 1, &qi, 0, nullptr, 4, ex };
	VKC(vkCreateDevice(pd, &di, nullptr, &dev));
#define GP(v, nm) v = (PFN_##nm)vkGetDeviceProcAddr(dev, #nm)
	GP(pCreateShaders, vkCreateShadersEXT);
	GP(pDestroyShader, vkDestroyShaderEXT);
	GP(pExecProps, vkGetPipelineExecutablePropertiesKHR);
	GP(pExecStats, vkGetPipelineExecutableStatisticsKHR);

	std::map<std::string, Mod> M;
	auto get = [&](bool vs, const std::string& k, const char* tag) -> Mod& {
		std::string id = O + "/" + (vs ? "v_" : "p_") + k + "." + tag + ".spv";
		auto it = M.find(id);
		if (it == M.end())
			it = M.emplace(id, load(id, vs)).first;
		return it->second;
	};
	std::ifstream pf(B + "/pairs.txt");
	std::vector<std::array<std::string, 2>> pairs;
	std::string a, b, c, d;
	while (pf >> a >> b >> c >> d && (int)pairs.size() < maxPairs)
		pairs.push_back({ a + "_" + b, c + "_" + d });
	FILE* csv = fopen((O + "/drv_" + sfx + ".csv").c_str(), "w");
	fprintf(csv, "pair,rep,variant,mono,gpl_vi,gpl_vs,gpl_fs,gpl_fo,gpl_link,eso_vs,eso_fs\n");
	FILE* sc = fopen((O + "/stats_" + sfx + ".csv").c_str(), "w");
	fprintf(sc, "pair,variant,kind,stat,value\n");
	const bool stateMode = getenv("STATEMODE") != nullptr;
	if (stateMode)
	{
		VkPipelineCacheCreateInfo pc{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
		VKC(vkCreatePipelineCache(dev, &pc, nullptr, &pcache));
		const char* nm[] = { "first", "identical", "cull back", "depth ALWAYS", "depth write off", "topology strip", "front face" };
		double sum[7]{};
		int h[7]{};
		int cnt = 0;
		for (size_t i = 0; i < pairs.size(); i++)
		{
			Mod& v = get(true, pairs[i][0], "opt");
			Mod& p = get(false, pairs[i][1], "opt");
			VkPipelineLayout lf = layout(&v, &p, false);
			for (int k = 0; k < 7; k++)
			{
				State s(v, p);
				if (k == 2) s.rs.cullMode = VK_CULL_MODE_BACK_BIT;
				if (k == 3) s.ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
				if (k == 4) s.ds.depthWriteEnable = VK_FALSE;
				if (k == 5) s.ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
				if (k == 6) s.rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
				double t0 = us();
				mono(v, p, s, lf);
				double t1 = us();
				if (i >= 5)
				{
					sum[k] += t1 - t0;
					h[k] += lastHit;
					if (!k) cnt++;
				}
			}
		}
		for (int k = 0; k < 7; k++)
			printf("  %-16s mean %.3f ms   full cache hits %d of %d\n", nm[k], sum[k] / cnt / 1e3, h[k], cnt);
		fflush(stdout);
		_Exit(0);
	}
	for (int rep = -1; rep < reps; rep++)
	{
		for (size_t i = 0; i < pairs.size(); i++)
		{
			if (rep < 0 && i >= 8)
				break; // warm-up
			for (const char* tag : tags)
			{
				Mod& v = get(true, pairs[i][0], tag);
				Mod& p = get(false, pairs[i][1], tag);
				State s(v, p);
				VkPipelineLayout lf = layout(&v, &p, false), li = layout(&v, &p, true), lv = layout(&v, nullptr, true), lp = layout(nullptr, &p, true);
				double t[9];
				if (esoOnly)
				{
					t[5] = us();
					VkShaderEXT ev = eso(v);
					t[6] = us();
					VkShaderEXT ep = eso(p);
					t[7] = us();
					if (rep >= 0)
						fprintf(csv, "%zu,%d,%s,0,0,0,0,0,0,%.1f,%.1f\n", i, rep, tag, t[6] - t[5], t[7] - t[6]);
					pDestroyShader(dev, ev, nullptr);
					pDestroyShader(dev, ep, nullptr);
					for (auto x : { lf, li, lv, lp })
						vkDestroyPipelineLayout(dev, x, nullptr);
					continue;
				}
				t[0] = us();
				VkPipeline m = mono(v, p, s, lf);
				double tm = us() - t[0];
				VkPipeline L[4];
				t[0] = us();
				L[0] = lib(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, s, nullptr, VK_NULL_HANDLE);
				t[1] = us();
				L[1] = lib(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, s, &v, lv);
				t[2] = us();
				L[2] = lib(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, s, &p, lp);
				t[3] = us();
				L[3] = lib(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, s, nullptr, VK_NULL_HANDLE);
				t[4] = us();
				VkPipeline k = linkp(L, li);
				t[5] = us();
				VkShaderEXT ev = eso(v);
				t[6] = us();
				VkShaderEXT ep = eso(p);
				t[7] = us();
				if (rep >= 0)
					fprintf(csv, "%zu,%d,%s,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f\n", i, rep, tag, tm, t[1] - t[0], t[2] - t[1], t[3] - t[2], t[4] - t[3], t[5] - t[4], t[6] - t[5], t[7] - t[6]);
				pDestroyShader(dev, ev, nullptr);
				pDestroyShader(dev, ep, nullptr);
				vkDestroyPipeline(dev, k, nullptr);
				vkDestroyPipeline(dev, m, nullptr);
				for (auto x : L)
					vkDestroyPipeline(dev, x, nullptr);
				if (rep == 0)
				{
					const VkPipelineCreateFlags cs = VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
					VkPipeline m2 = mono(v, p, s, lf, cs);
					L[0] = lib(1, s, nullptr, VK_NULL_HANDLE, cs);
					L[1] = lib(2, s, &v, lv, cs);
					L[2] = lib(4, s, &p, lp, cs);
					L[3] = lib(8, s, nullptr, VK_NULL_HANDLE, cs);
					VkPipeline k2 = linkp(L, li, cs);
					for (auto& [nm, val] : stats(m2))
						fprintf(sc, "%zu,%s,mono,%s,%.3f\n", i, tag, nm.c_str(), val);
					for (auto& [nm, val] : stats(k2))
						fprintf(sc, "%zu,%s,gpl,%s,%.3f\n", i, tag, nm.c_str(), val);
					vkDestroyPipeline(dev, m2, nullptr);
					vkDestroyPipeline(dev, k2, nullptr);
					for (auto x : L)
						vkDestroyPipeline(dev, x, nullptr);
				}
				for (auto x : { lf, li, lv, lp })
					vkDestroyPipelineLayout(dev, x, nullptr);
			}
		}
	}
	printf("cache hits reported by the driver on monolithic creates: %d\n", hits.load());
	if (doThreads)
	{
		std::ifstream uf(B + "/unique.txt");
		std::string t;
		std::vector<Mod*> U;
		while (uf >> t >> a >> b)
			U.push_back(&get(t == "v", a + "_" + b, "opt"));
		size_t words = 0;
		for (auto* u : U)
			words += u->code.size();
		printf("whole game, one variant per guest program: %zu shaders, %.1f MB SPIR-V\n", U.size(), words * 4 / 1e6);
		for (int T : { 16, 8, 1 })
		{
			std::atomic<size_t> next{ 0 };
			std::vector<VkShaderEXT> out(U.size());
			double t0 = us();
			std::vector<std::thread> th;
			for (int k = 0; k < T; k++)
			{
				th.emplace_back([&] {
					for (size_t i; (i = next++) < U.size();)
						out[i] = eso(*U[i]);
				});
			}
			for (auto& x : th)
				x.join();
			double t1 = us();
			printf("  shader objects on %2d threads: %.2f s wall\n", T, (t1 - t0) / 1e6);
			fflush(stdout);
			for (auto x : out)
				pDestroyShader(dev, x, nullptr);
		}
	}
	fclose(csv);
	fclose(sc);
	fflush(stdout);
	_Exit(0);
}
