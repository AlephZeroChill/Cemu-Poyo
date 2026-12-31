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
#include <filesystem>
#include <fstream>
#include <random>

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
		fprintf(stderr, "usage: %s <corpus.bin> <out_dir>\n", argv[0]);
		return 1;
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
	uint32 fails = 0;
	const uint32 warm = std::min<uint32>(40, n);
	for (uint32 k = 0; k < n + warm; k++)
	{
		const uint32 idx = order[k < warm ? k : k - warm];
		E& s = S[idx];
		auto lcr = std::make_unique<LatteContextRegister>();
		Latte::LoadGPURegisterState(*lcr, s.regs);
		LatteGPUState.contextNew = *lcr;
		LatteDecompilerOptions opt;
		opt.usesGeometryShader = s.gs != 0;
		opt.strictMul = true;
		opt.useTFViaSSBO = true;
		opt.spirvInstrinsics.hasRoundingModeRTEFloat32 = true;
		LatteDecompilerOutput_t d{};
		LatteFetchShader* metaFs = nullptr;
		double t0 = us();
		LatteShader_UpdatePSInputs(lcr->GetRawView());
		if (s.type == 0)
		{
			auto h = LatteFetchShader::CalculateCacheHash((uint32*)s.fs.data(), s.fs.size());
			auto* fs = metaFs = LatteShaderRecompiler_createFetchShader(h, lcr->GetRawView(), (uint32*)s.fs.data(), s.fs.size());
			LatteDecompiler_DecompileVertexShader(s.base, lcr->GetRawView(), s.prog.data(), s.prog.size(), fs, opt, &d);
		}
		else
		{
			LatteDecompiler_DecompilePixelShader(s.base, lcr->GetRawView(), s.prog.data(), s.prog.size(), opt, &d);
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
		if (!d.shader || d.shader->hasError || !d.shader->strBuf_shaderSource)
		{
			fails++;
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
	printf("done, failures %u of %u\n", fails, n);
	fflush(stdout);
	_exit(0);
}
