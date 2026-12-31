// Offline timing and SPIR-V export harness for the existing Latte shader front end (decompile -> GLSL -> glslang).
#include "Common/precompiled.h"
#include "Cafe/HW/Latte/Core/LatteConst.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"
#include "Cafe/HW/Latte/Common/RegisterSerializer.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "util/helpers/StringBuf.h"
#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#if !defined(_WIN32)
#include <dlfcn.h>
#endif

void LatteShader_UpdatePSInputs(uint32* contextRegisters);

// Symbols that normally live in the emulator's main.cpp; never reached here.
std::atomic_bool g_isGPUInitFinished = false;
void HandlePostUpdate() {}
void CemuCommonInit() {}

struct E
{
	uint32 type;
	uint64 base, aux;
	uint32 gs;
	Latte::GPUCompactedRegisterState regs;
	std::vector<uint8> fs, prog;
};

static double us()
{
	return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct FakeRenderer
{
	alignas(64) unsigned char mem[1 << 16];
};

int main(int argc, char** argv)
{
	if (argc < 3)
	{
		fprintf(stderr, "usage: %s <corpus.bin> <out_dir> [--stateless] [--spirv]\n", argv[0]);
		return 1;
	}
	bool statelessMode = false;
	bool directSpirvMode = false;
	bool auditAbiMode = false;
	for (int i = 3; i < argc; i++)
	{
		if (strcmp(argv[i], "--stateless") == 0)
			statelessMode = true;
		else if (strcmp(argv[i], "--spirv") == 0)
		{
			statelessMode = true;
			directSpirvMode = true;
		}
		else if (strcmp(argv[i], "--audit-abi") == 0)
		{
			statelessMode = true;
			auditAbiMode = true;
		}
	}
	const std::string out = argv[2];
	std::filesystem::create_directories(out);
	std::ifstream f(argv[1], std::ios::binary);
	if (!f)
	{
		fprintf(stderr, "failed to open %s\n", argv[1]);
		return 1;
	}
	uint32 n = 0;
	f.read((char*)&n, 4);
	std::vector<E> S(n);
	auto rd = [&](auto& v) { f.read((char*)&v, sizeof(v)); };
	for (auto& s : S)
	{
		rd(s.type);
		rd(s.base);
		rd(s.aux);
		rd(s.gs);
		rd(s.regs);
		uint32 l = 0;
		rd(l);
		s.fs.resize(l);
		f.read((char*)s.fs.data(), l);
		rd(l);
		s.prog.resize(l);
		f.read((char*)s.prog.data(), l);
	}
	// Only GetType() (a plain field) is used by the decompiler: locate that field instead of building a whole renderer.
	static FakeRenderer fake{};
	Renderer* r = reinterpret_cast<Renderer*>(fake.mem);
	{
		bool ok = false;
		const uint32 vk = (uint32)RendererAPI::Vulkan;
		const uint32 z = 0;
		for (size_t o = 8; o + 4 <= sizeof(fake.mem) && !ok; o += 4)
		{
			memcpy(fake.mem + o, &vk, 4);
			asm volatile("" : : "r"(fake.mem) : "memory");
			if (r->GetType() == RendererAPI::Vulkan)
			{
				ok = true;
				printf("renderer type field at +%zu\n", o);
			}
			else
			{
				memcpy(fake.mem + o, &z, 4);
			}
		}
		if (!ok)
		{
			puts("no renderer type field");
			return 1;
		}
	}
	g_renderer.reset(r);
	glslang::InitializeProcess();
	std::vector<uint32> order(n);
	for (uint32 i = 0; i < n; i++)
		order[i] = i;
	std::mt19937 rng(1);
	std::shuffle(order.begin(), order.end(), rng);
	FILE* csv = fopen((out + "/oldfe.csv").c_str(), "w");
	if (!csv)
	{
		fprintf(stderr, "failed to open %s/oldfe.csv\n", out.c_str());
		return 1;
	}
	fprintf(csv, "idx,type,base,aux,prog_bytes,decompile_us,preprocess_us,parse_us,link_us,spv_noopt_us,spv_opt_us,glsl_bytes,noopt_words,opt_words\n");
	TBuiltInResource Res = *GetDefaultResources();
	Res.maxDrawBuffers = 32;
	Res.limits.generalUniformIndexing = true;
	if (statelessMode)
	{
		Res.maxVertexOutputVectors = 32;
		Res.maxFragmentInputVectors = 32;
		Res.maxVertexOutputComponents = 128;
		Res.maxFragmentInputComponents = 128;
		Res.maxVaryingFloats = 128;
		Res.maxVaryingVectors = 32;
		Res.maxVaryingComponents = 128;
	}
	LatteDecompilerSemanticLocationMap semMap;
	struct InvGroup { std::string firstGlsl; std::vector<uint32> firstSpv; uint32 count = 0; uint32 glslDiff = 0; uint32 spvDiff = 0; };
	std::map<std::string, InvGroup> invGroups;
	uint32 fails = 0;
	uint32 skippedGs = 0;
	uint32 directSpirvOk = 0;
	uint32 directSpirvFallback = 0;
	uint32 spvValOk = 0;
	uint32 spvValFail = 0;
	double totalDirectUs = 0.0;

	// Optional Khronos libSPIRV-Tools-shared.so validator (SPV_ENV_VULKAN_1_1 = 18)
	struct SpvDiagnostic { struct { size_t line, col, index; } pos; char* error; bool isText; };
	using FnCreateCtx = void*(*)(int);
	using FnValidate = int(*)(const void*, const uint32*, size_t, SpvDiagnostic**);
	using FnDestroyDiag = void(*)(SpvDiagnostic*);
	void* spvToolsLib = nullptr;
	void* spvToolsCtx = nullptr;
	FnValidate fnValidate = nullptr;
	FnDestroyDiag fnDestroyDiag = nullptr;
#if !defined(_WIN32)
	if (directSpirvMode || auditAbiMode)
	{
		spvToolsLib = dlopen("libSPIRV-Tools-shared.so", RTLD_LAZY);
		if (spvToolsLib)
		{
			auto fnCreate = (FnCreateCtx)dlsym(spvToolsLib, "spvContextCreate");
			fnValidate = (FnValidate)dlsym(spvToolsLib, "spvValidateBinary");
			fnDestroyDiag = (FnDestroyDiag)dlsym(spvToolsLib, "spvDiagnosticDestroy");
			if (fnCreate && fnValidate && fnDestroyDiag)
				spvToolsCtx = fnCreate(18); // SPV_ENV_VULKAN_1_1 (SPIR-V 1.3)
		}
	}
#endif
	if (auditAbiMode)
	{
		std::filesystem::create_directories(out + "/ref");
		std::filesystem::create_directories(out + "/new");
		std::filesystem::create_directories(out + "/glsl");
		FILE* mf = fopen((out + "/oracle_meta.tsv").c_str(), "w");
		fprintf(mf, "name\ttype\tufBind\tufSize\tlocWS\tlocZ\tlocAttr\tattrCnt\tlocAlphaRef\tlocAlphaFunc\tlocPtSz\tlocFragCoord\tlocVpi\tlocSb0\tlocSb1\tlocSb2\tlocSb3\tlocSbEn\toutMask\n");
		uint32 checked = 0, abiMismatches = 0, valFails = 0, fallbackCnt = 0, glslFails = 0;
		for (uint32 idx = 0; idx < n; idx++)
		{
			E& s = S[idx];
			if (s.gs != 0)
				continue;
			auto lcr = std::make_unique<LatteContextRegister>();
			Latte::LoadGPURegisterState(*lcr, s.regs);
			LatteGPUState.contextNew = *lcr;
			LatteDecompilerOptions optRef{};
			optRef.usesGeometryShader = false;
			optRef.strictMul = true;
			optRef.useTFViaSSBO = true;
			optRef.spirvInstrinsics.hasRoundingModeRTEFloat32 = true;
			optRef.stateIndependentMode = true;
			optRef.semanticLocationMap = &semMap;
			optRef.statelessDynamicAlphaTest = (s.type == 1 && lcr->SX_ALPHA_TEST_CONTROL.get_ALPHA_TEST_ENABLE() != 0);
			optRef.useDirectSpirv = false;

			LatteDecompilerOptions optNew = optRef;
			optNew.useDirectSpirv = true;

			LatteDecompilerOutput_t dRef{}, dNew{};
			LatteShader_UpdatePSInputs(lcr->GetRawView());
			if (s.type == 0)
			{
				LatteDecompiler_DecompileVertexShader(0, lcr->GetRawView(), s.prog.data(), s.prog.size(), nullptr, optRef, &dRef);
				LatteDecompiler_DecompileVertexShader(0, lcr->GetRawView(), s.prog.data(), s.prog.size(), nullptr, optNew, &dNew);
			}
			else
			{
				LatteDecompiler_DecompilePixelShader(0, lcr->GetRawView(), s.prog.data(), s.prog.size(), optRef, &dRef);
				LatteDecompiler_DecompilePixelShader(0, lcr->GetRawView(), s.prog.data(), s.prog.size(), optNew, &dNew);
			}
			if (!dRef.shader || dRef.shader->hasError || !dRef.shader->strBuf_shaderSource)
			{
				glslFails++;
				continue;
			}
			if (!dNew.shader || dNew.shader->hasError || dNew.shader->spirvBinary.empty())
			{
				fallbackCnt++;
				continue;
			}
			checked++;
			const auto* a = dRef.shader;
			const auto* b = dNew.shader;
			const auto& oa = dRef.uniformOffsetsVK;
			const auto& ob = dNew.uniformOffsetsVK;
			const auto& ra = dRef.resourceMappingVK;
			const auto& rb = dNew.resourceMappingVK;
			std::string diffs;
			auto chk = [&](const char* fld, sint64 va, sint64 vb) {
				if (va != vb)
					diffs += fmt::format(" {}({}!={})", fld, va, vb);
			};
			chk("uniformMode", a->uniformMode, b->uniformMode);
			chk("offset_endOfBlock", oa.offset_endOfBlock, ob.offset_endOfBlock);
			chk("offset_remapped", oa.offset_remapped, ob.offset_remapped);
			chk("offset_uniformRegister", oa.offset_uniformRegister, ob.offset_uniformRegister);
			chk("count_uniformRegister", oa.count_uniformRegister, ob.count_uniformRegister);
			chk("offset_ws", oa.offset_windowSpaceToClipSpaceTransform, ob.offset_windowSpaceToClipSpaceTransform);
			chk("offset_z", oa.offset_zTransform, ob.offset_zTransform);
			chk("offset_attr", oa.offset_attrDecodeFlags, ob.offset_attrDecodeFlags);
			chk("offset_alphaRef", oa.offset_alphaTestRef, ob.offset_alphaTestRef);
			chk("offset_alphaFunc", oa.offset_alphaTestFunc, ob.offset_alphaTestFunc);
			chk("offset_ptSz", oa.offset_pointSize, ob.offset_pointSize);
			chk("offset_fragCoord", oa.offset_fragCoordScale, ob.offset_fragCoordScale);
			chk("offset_vpi", oa.offset_verticesPerInstance, ob.offset_verticesPerInstance);
			chk("offset_sbEn", oa.offset_streamoutEnable, ob.offset_streamoutEnable);
			for (int i = 0; i < 4; i++)
				chk("offset_sb", oa.offset_streamoutBufferBase[i], ob.offset_streamoutBufferBase[i]);
			for (int i = 0; i < LATTE_NUM_MAX_TEX_UNITS; i++)
			{
				chk("offset_texScale", oa.offset_texScale[i], ob.offset_texScale[i]);
				chk("offset_fbFetch", oa.offset_framebufferFetchSize[i], ob.offset_framebufferFetchSize[i]);
			}
			chk("ufBind", ra.uniformVarsBufferBindingPoint, rb.uniformVarsBufferBindingPoint);
			chk("tfBind", ra.tfStorageBindingPoint, rb.tfStorageBindingPoint);
			for (int i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
				chk("ubBind", ra.uniformBuffersBindingPoint[i], rb.uniformBuffersBindingPoint[i]);
			for (int i = 0; i < LATTE_NUM_MAX_TEX_UNITS; i++)
			{
				chk("texBind", ra.textureUnitToBindingPoint[i], rb.textureUnitToBindingPoint[i]);
				chk("texDim", (sint64)a->textureUnitDim[i], (sint64)b->textureUnitDim[i]);
			}
			chk("attrCnt", a->statelessAttrCount, b->statelessAttrCount);
			for (uint32 i = 0; i < std::min(a->statelessAttrCount, b->statelessAttrCount); i++)
				chk("attrSem", a->statelessAttrSemantics[i], b->statelessAttrSemantics[i]);
			chk("outMask", a->pixelColorOutputMask, b->pixelColorOutputMask);
			chk("remappedCnt", (sint64)a->list_remappedUniformEntries.size(), (sint64)b->list_remappedUniformEntries.size());
			for (size_t i = 0; i < std::min(a->list_remappedUniformEntries.size(), b->list_remappedUniformEntries.size()); i++)
			{
				chk("remapIdx", a->list_remappedUniformEntries[i].index, b->list_remappedUniformEntries[i].index);
				chk("remapBuf", a->list_remappedUniformEntries[i].kcacheBankId, b->list_remappedUniformEntries[i].kcacheBankId);
			}

			std::string name = fmt::format("{}_{:016x}_{:016x}", s.type ? "p" : "v", s.base, s.aux);
			if (!diffs.empty())
			{
				abiMismatches++;
				if (abiMismatches <= 25)
					printf("ABI MISMATCH #%u %s:%s\n", abiMismatches, name.c_str(), diffs.c_str());
			}
			if (spvToolsCtx && fnValidate)
			{
				SpvDiagnostic* diag = nullptr;
				if (fnValidate(spvToolsCtx, b->spirvBinary.data(), b->spirvBinary.size(), &diag) != 0)
				{
					valFails++;
					if (valFails <= 10)
						printf("SPIRV-VAL FAIL #%u %s: %s\n", valFails, name.c_str(), diag && diag->error ? diag->error : "unknown");
				}
				if (diag)
					fnDestroyDiag(diag);
			}

			// Compile GLSL reference to SPIR-V (unoptimized, matching Cemu runtime)
			std::string glsl(a->strBuf_shaderSource->c_str());
			const EShLanguage st = s.type == 0 ? EShLangVertex : EShLangFragment;
			glslang::TShader sh(st);
			const char* cstr = glsl.c_str();
			sh.setStrings(&cstr, 1);
			sh.setEnvInput(glslang::EShSourceGlsl, st, glslang::EShClientVulkan, 100);
			sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
			sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
			std::string pre;
			glslang::TShader::ForbidIncluder inc;
			EShMessages msg = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
			if (!sh.preprocess(&Res, 450, ENoProfile, false, false, msg, &pre, inc))
			{
				glslFails++;
				continue;
			}
			const char* pc = pre.c_str();
			sh.setStrings(&pc, 1);
			if (!sh.parse(&Res, 100, false, msg))
			{
				glslFails++;
				continue;
			}
			glslang::TProgram pr;
			pr.addShader(&sh);
			if (!pr.link(msg) || !pr.mapIO())
			{
				glslFails++;
				continue;
			}
			std::vector<uint32> refSpv;
			spv::SpvBuildLogger lg;
			glslang::SpvOptions o1;
			o1.disableOptimizer = true;
			o1.validate = false;
			glslang::GlslangToSpv(*pr.getIntermediate(st), refSpv, &lg, &o1);

			{
				std::ofstream q(out + "/glsl/" + name + ".glsl", std::ios::binary);
				q.write(glsl.data(), glsl.size());
			}
			{
				std::ofstream q(out + "/ref/" + name + ".spv", std::ios::binary);
				q.write((const char*)refSpv.data(), refSpv.size() * 4);
			}
			{
				std::ofstream q(out + "/new/" + name + ".spv", std::ios::binary);
				q.write((const char*)b->spirvBinary.data(), b->spirvBinary.size() * 4);
			}
			fprintf(mf, "%s\t%u\t%d\t%u\t%d\t%d\t%d\t%u\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%u\n",
				name.c_str(), s.type, ra.uniformVarsBufferBindingPoint, oa.offset_endOfBlock,
				oa.offset_windowSpaceToClipSpaceTransform,
				oa.offset_zTransform,
				oa.offset_attrDecodeFlags,
				a->statelessAttrCount,
				oa.offset_alphaTestRef,
				oa.offset_alphaTestFunc,
				oa.offset_pointSize,
				oa.offset_fragCoordScale,
				oa.offset_verticesPerInstance,
				oa.offset_streamoutBufferBase[0],
				oa.offset_streamoutBufferBase[1],
				oa.offset_streamoutBufferBase[2],
				oa.offset_streamoutBufferBase[3],
				oa.offset_streamoutEnable,
				a->pixelColorOutputMask);
		}
		fclose(mf);
		printf("ABI audit complete: checked=%u abi_mismatches=%u val_fails=%u fallbacks=%u glsl_fails=%u semantics=%u\n",
			checked, abiMismatches, valFails, fallbackCnt, glslFails, semMap.nextLocation);
		fflush(stdout);
		_exit((abiMismatches || valFails) ? 2 : 0);
	}
	const uint32 warm = std::min<uint32>(40, n);
	for (uint32 k = 0; k < n + warm; k++)
	{
		const uint32 idx = order[k < warm ? k : k - warm];
		E& s = S[idx];
		if (statelessMode && s.gs != 0)
		{
			if (k >= warm)
				skippedGs++;
			continue;
		}
		auto lcr = std::make_unique<LatteContextRegister>();
		Latte::LoadGPURegisterState(*lcr, s.regs);
		LatteGPUState.contextNew = *lcr;
		LatteDecompilerOptions opt;
		opt.usesGeometryShader = s.gs != 0;
		opt.strictMul = true;
		opt.useTFViaSSBO = true;
		opt.spirvInstrinsics.hasRoundingModeRTEFloat32 = true;
		if (statelessMode)
		{
			opt.stateIndependentMode = true;
			opt.semanticLocationMap = &semMap;
			opt.statelessDynamicAlphaTest = (s.type == 1 && lcr->SX_ALPHA_TEST_CONTROL.get_ALPHA_TEST_ENABLE() != 0);
			opt.useDirectSpirv = directSpirvMode;
		}
		LatteDecompilerOutput_t d{};
		LatteFetchShader* metaFs = nullptr;
		double t0 = us();
		LatteShader_UpdatePSInputs(lcr->GetRawView());
		if (s.type == 0)
		{
			if (statelessMode)
			{
				LatteDecompiler_DecompileVertexShader(0, lcr->GetRawView(), s.prog.data(), s.prog.size(), nullptr, opt, &d);
			}
			else
			{
				auto h = LatteFetchShader::CalculateCacheHash((uint32*)s.fs.data(), s.fs.size());
				auto* fs = metaFs = LatteShaderRecompiler_createFetchShader(h, lcr->GetRawView(), (uint32*)s.fs.data(), s.fs.size());
				LatteDecompiler_DecompileVertexShader(s.base, lcr->GetRawView(), s.prog.data(), s.prog.size(), fs, opt, &d);
			}
		}
		else
		{
			LatteDecompiler_DecompilePixelShader(statelessMode ? 0 : s.base, lcr->GetRawView(), s.prog.data(), s.prog.size(), opt, &d);
		}
		double t1 = us();
		if (getenv("META"))
		{
			if (k < warm)
				continue;
			static FILE* mf = fopen((out + "/meta.csv").c_str(), "w");
			if (s.type == 0)
			{
				auto* fsh = d.shader->compatibleFetchShader ? d.shader->compatibleFetchShader : metaFs;
				std::string g;
				for (auto& bg : fsh->bufferGroups)
					g += fmt::format("{} ", bg.attributeBufferIndex);
				fprintf(mf, "V,%016llx,%016llx,%016llx,%u,%s\n", (unsigned long long)s.base, (unsigned long long)s.aux, (unsigned long long)fsh->getVkPipelineHashFragment(), fsh->stepRateRegMask, g.c_str());
			}
			else
			{
				fprintf(mf, "P,%016llx,%016llx,0,%u,\n", (unsigned long long)s.base, (unsigned long long)s.aux, d.shader->pixelColorOutputMask);
			}
			fflush(mf);
			continue;
		}
		if (!d.shader || d.shader->hasError || (!d.shader->strBuf_shaderSource && d.shader->spirvBinary.empty()))
		{
			fails++;
			continue;
		}
		if (directSpirvMode || auditAbiMode)
		{
			if (k < warm)
				continue;
			if (!d.shader->spirvBinary.empty())
			{
				directSpirvOk++;
				totalDirectUs += (t1 - t0);
				if (spvToolsCtx)
				{
					SpvDiagnostic* diag = nullptr;
					int rc = fnValidate(spvToolsCtx, d.shader->spirvBinary.data(), d.shader->spirvBinary.size(), &diag);
					if (rc == 0)
						spvValOk++;
					else
					{
						if (spvValFail < 10)
							printf("SPIR-V val fail #%u (%c %016llx_%016llx): %s\n", spvValFail + 1, s.type ? 'P' : 'V',
								(unsigned long long)s.base, (unsigned long long)s.aux, diag && diag->error ? diag->error : "unknown");
						spvValFail++;
					}
					if (diag) fnDestroyDiag(diag);
				}
				fprintf(csv, "%u,%c,%016llx,%016llx,%zu,%.1f,0,0,0,0,0,0,%zu,%zu\n",
					idx, s.type ? 'P' : 'V', (unsigned long long)s.base, (unsigned long long)s.aux,
					s.prog.size(), t1 - t0, d.shader->spirvBinary.size(), d.shader->spirvBinary.size());
				auto w = [&](const char* tag, const void* p, size_t len) {
					std::ofstream q(fmt::format("{}/{}_{:016x}_{:016x}.{}", out, s.type ? "p" : "v", s.base, s.aux, tag), std::ios::binary);
					q.write((const char*)p, len);
				};
				w("noopt.spv", d.shader->spirvBinary.data(), d.shader->spirvBinary.size() * 4);
				w("opt.spv", d.shader->spirvBinary.data(), d.shader->spirvBinary.size() * 4);
			}
			else
			{
				directSpirvFallback++;
			}
			continue;
		}
		std::string glsl(d.shader->strBuf_shaderSource->c_str());
		const EShLanguage st = s.type == 0 ? EShLangVertex : EShLangFragment;
		glslang::TShader sh(st);
		const char* c = glsl.c_str();
		sh.setStrings(&c, 1);
		sh.setEnvInput(glslang::EShSourceGlsl, st, glslang::EShClientVulkan, 100);
		sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
		sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
		std::string pre;
		glslang::TShader::ForbidIncluder inc;
		EShMessages m = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
		double t2 = us();
		if (!sh.preprocess(&Res, 450, ENoProfile, false, false, m, &pre, inc))
		{
			fails++;
			continue;
		}
		const char* pc = pre.c_str();
		sh.setStrings(&pc, 1);
		double t3 = us();
		if (!sh.parse(&Res, 100, false, m))
		{
			if (fails++ < 3)
				printf("parse fail: %s\n", sh.getInfoLog());
			continue;
		}
		double t4 = us();
		glslang::TProgram pr;
		pr.addShader(&sh);
		if (!pr.link(m) || !pr.mapIO())
		{
			fails++;
			continue;
		}
		double t5 = us();
		std::vector<uint32> a, b;
		spv::SpvBuildLogger lg;
		glslang::SpvOptions o1;
		o1.disableOptimizer = true;
		o1.validate = false;
		glslang::GlslangToSpv(*pr.getIntermediate(st), a, &lg, &o1);
		double t6 = us();
		glslang::SpvOptions o2;
		o2.disableOptimizer = false;
		o2.validate = false;
		o2.optimizeSize = true;
		glslang::GlslangToSpv(*pr.getIntermediate(st), b, &lg, &o2);
		double t7 = us();
		if (k < warm)
			continue;
		if (statelessMode)
		{
			// Build guest-only key (program + guest shader header registers + PS dynamicAlphaTest flag)
			uint32* rv = lcr->GetRawView();
			std::string gkey;
			gkey.push_back(s.type ? 'P' : 'V');
			gkey.append((const char*)s.prog.data(), s.prog.size());
			auto appendU32 = [&](uint32 v) { gkey.append((const char*)&v, 4); };
			if (s.type == 0)
			{
				for (uint32 i = 0; i < 32; i++)
					appendU32(rv[mmSQ_VTX_SEMANTIC_0 + i] & 0xFF);
				uint32 numOut = std::min<uint32>(32, ((rv[mmSPI_VS_OUT_CONFIG] >> 1) & 0x1F) + 1);
				appendU32(numOut);
				for (uint32 i = 0; i < numOut; i++)
					appendU32((rv[mmSPI_VS_OUT_ID_0 + (i / 4)] >> (8 * (i % 4))) & 0xFF);
				if (d.streamoutBufferWriteMask.any())
				{
					for (uint32 i = 0; i < LATTE_NUM_STREAMOUT_BUFFER; i++)
						if (d.streamoutBufferWriteMask[i])
							appendU32(rv[mmVGT_STRMOUT_VTX_STRIDE_0 + i * 4]);
				}
			}
			else
			{
				appendU32(opt.statelessDynamicAlphaTest ? 1u : 0u);
				appendU32(rv[mmCB_SHADER_MASK]);
				appendU32(rv[mmCB_SHADER_CONTROL]);
				appendU32(rv[mmSPI_PS_IN_CONTROL_0]);
				appendU32(rv[mmSPI_PS_IN_CONTROL_1] & (0x1FFu << 8));
				uint32 numIn = std::min<uint32>(32, rv[mmSPI_PS_IN_CONTROL_0] & 0x3F);
				for (uint32 i = 0; i < numIn; i++)
					appendU32(rv[mmSPI_PS_INPUT_CNTL_0 + i]);
			}
			auto& grp = invGroups[gkey];
			if (grp.count == 0)
			{
				grp.firstGlsl = glsl;
				grp.firstSpv = b;
			}
			else
			{
				if (grp.firstGlsl != glsl) grp.glslDiff++;
				if (grp.firstSpv != b) grp.spvDiff++;
			}
			grp.count++;
		}
		fprintf(csv, "%u,%c,%016llx,%016llx,%zu,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%zu,%zu,%zu\n", idx, s.type ? 'P' : 'V', (unsigned long long)s.base, (unsigned long long)s.aux, s.prog.size(), t1 - t0, t3 - t2, t4 - t3, t5 - t4, t6 - t5, t7 - t6, glsl.size(), a.size(), b.size());
		auto w = [&](const char* tag, const void* p, size_t len) {
			std::ofstream q(fmt::format("{}/{}_{:016x}_{:016x}.{}", out, s.type ? "p" : "v", s.base, s.aux, tag), std::ios::binary);
			q.write((const char*)p, len);
		};
		w("noopt.spv", a.data(), a.size() * 4);
		w("opt.spv", b.data(), b.size() * 4);
		w("glsl", glsl.data(), glsl.size());
	}
	fclose(csv);
	if (directSpirvMode || auditAbiMode)
	{
		printf("direct_spirv: ok=%u fallback=%u avg_us=%.1f spirv_val[ok=%u fail=%u] semantics=%u\n",
			directSpirvOk, directSpirvFallback,
			directSpirvOk ? (totalDirectUs / directSpirvOk) : 0.0,
			spvValOk, spvValFail, semMap.nextLocation);
	}
	else if (statelessMode)
	{
		uint32 multi = 0, glslOk = 0, spvOk = 0;
		for (auto& [k, g] : invGroups)
		{
			if (g.count > 1)
			{
				multi++;
				if (g.glslDiff == 0) glslOk++;
				if (g.spvDiff == 0) spvOk++;
			}
		}
		printf("stateless: semantics=%u skipped_gs=%u unique_guest_keys=%zu multi_variant_groups=%u glsl_identical=%u spv_identical=%u\n",
			semMap.nextLocation, skippedGs, invGroups.size(), multi, glslOk, spvOk);
	}
	printf("done, failures %u of %u\n", fails, n);
	fflush(stdout);
	_exit(0);
}
