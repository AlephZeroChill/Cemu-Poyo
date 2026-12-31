#pragma once

#include <cstdint>
#include <vector>

struct LatteDecompilerShaderContext;
struct LatteDecompilerShader;

namespace LatteSpirv
{
	struct TranslateStats
	{
		uint32_t irInstCount{ 0 };
		uint32_t liveIrInstCount{ 0 };
		uint32_t localVarCount{ 0 };
		uint32_t spirvWordCount{ 0 };
	};

	// Translate an analyzed stateless Vertex or Pixel shader directly to SPIR-V 1.3 binary.
	// Populates shaderContext->output->uniformOffsetsVK (and GL), shader->statelessVsExportSemanticMask,
	// and outSpirv on success. Returns false if the shader uses an unsupported feature (caller should
	// fall back to the legacy GLSL emitter).
	bool TranslateToSpirv(
		LatteDecompilerShaderContext* shaderContext,
		LatteDecompilerShader* shader,
		std::vector<uint32_t>& outSpirv,
		const char** outRejectReason = nullptr,
		TranslateStats* outStats = nullptr);
}
