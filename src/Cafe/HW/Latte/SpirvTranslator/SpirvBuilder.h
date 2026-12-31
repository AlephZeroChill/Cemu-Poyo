#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <glslang/SPIRV/spirv.hpp>

namespace LatteSpirv
{
	// Standard GLSL.std.450 extended instruction opcodes (Khronos unified spec)
	enum class GlslStd450 : uint32_t
	{
		RoundEven = 2,
		Trunc = 3,
		FAbs = 4,
		Floor = 8,
		Fract = 10,
		Sin = 13,
		Cos = 14,
		Exp2 = 29,
		Log2 = 30,
		Sqrt = 31,
		FMin = 37,
		UMin = 38,
		SMin = 39,
		FMax = 40,
		UMax = 41,
		SMax = 42,
		FClamp = 43,
		UnpackHalf2x16 = 62,
	};

	using SpvId = uint32_t;

	class SpirvBuilder
	{
	public:
		SpirvBuilder();

		void SetExecutionModel(spv::ExecutionModel model);
		void AddCapability(spv::Capability cap);
		void AddExtension(std::string_view ext);
		void AddExecutionMode(spv::ExecutionMode mode);
		void AddExecutionModeLiteral(spv::ExecutionMode mode, uint32_t literal);

		SpvId AllocId() { return m_nextId++; }
		SpvId GlslStd450Id() const { return m_glslStd450Id; }

		// Basic interned types
		SpvId TypeVoid();
		SpvId TypeBool();
		SpvId TypeF32();
		SpvId TypeI32();
		SpvId TypeU32();
		SpvId TypeVec(SpvId elemType, uint32_t count);
		SpvId TypeArray(SpvId elemType, uint32_t length, uint32_t arrayStride = 0);
		SpvId TypeRuntimeArray(SpvId elemType, uint32_t arrayStride);
		SpvId TypeStruct(const std::vector<SpvId>& memberTypes);
		SpvId TypePointer(spv::StorageClass sc, SpvId pointeeType);
		SpvId TypeImage(SpvId sampledType, spv::Dim dim, uint32_t depth, uint32_t arrayed, uint32_t ms, uint32_t sampled, spv::ImageFormat fmt = spv::ImageFormatUnknown);
		SpvId TypeSampledImage(SpvId imageType);

		// Interned constants
		SpvId ConstBool(bool v);
		SpvId ConstF32(float v);
		SpvId ConstF32Bits(uint32_t bits);
		SpvId ConstI32(int32_t v);
		SpvId ConstU32(uint32_t v);
		SpvId ConstComposite(SpvId compositeType, const std::vector<SpvId>& constituents);

		// Decorations
		void Decorate(SpvId target, spv::Decoration dec);
		void DecorateLiteral(SpvId target, spv::Decoration dec, uint32_t literal);
		void MemberDecorate(SpvId structType, uint32_t member, spv::Decoration dec);
		void MemberDecorateLiteral(SpvId structType, uint32_t member, spv::Decoration dec, uint32_t literal);

		// Global & local variables
		SpvId AddGlobalVariable(SpvId pointeeType, spv::StorageClass sc, bool addToEntryPointInterface = false);
		SpvId AddLocalVariable(SpvId pointeeType, SpvId initializer = 0);

		// Function / basic block emission
		void BeginMainFunction();
		void EndMainFunction();
		void EmitLabel(SpvId labelId);
		bool IsBlockTerminated() const { return m_blockTerminated; }

		// Generic instruction emitters into main() body
		void EmitOp(spv::Op op, std::initializer_list<uint32_t> words);
		SpvId EmitOpRes(spv::Op op, SpvId resultType, std::initializer_list<uint32_t> operands);
		SpvId EmitOpResVec(spv::Op op, SpvId resultType, const std::vector<uint32_t>& operands);
		SpvId EmitGlslExt(SpvId resultType, GlslStd450 extOp, std::initializer_list<SpvId> operands);

		// Terminators & structured merge
		void EmitSelectionMerge(SpvId mergeLabel);
		void EmitLoopMerge(SpvId mergeLabel, SpvId continueLabel, uint32_t loopControl = 0);
		void EmitBranch(SpvId targetLabel);
		void EmitBranchConditional(SpvId cond, SpvId trueLabel, SpvId falseLabel);
		void EmitKill();
		void EmitReturn();

		// Finalize and return complete SPIR-V 1.3 binary
		std::vector<uint32_t> Finish();

	private:
		static void PushOp(std::vector<uint32_t>& buf, spv::Op op, std::initializer_list<uint32_t> words);
		static void PushOpVec(std::vector<uint32_t>& buf, spv::Op op, const std::vector<uint32_t>& words);
		static void PushString(std::vector<uint32_t>& buf, std::string_view s);

		SpvId m_nextId{ 1 };
		SpvId m_glslStd450Id{ 0 };
		SpvId m_mainFuncId{ 0 };
		SpvId m_mainEntryLabel{ 0 };
		spv::ExecutionModel m_execModel{ spv::ExecutionModelVertex };
		bool m_blockTerminated{ false };

		std::vector<spv::Capability> m_capabilities;
		std::vector<std::string> m_extensions;
		std::vector<SpvId> m_interfaceVars;
		std::vector<uint32_t> m_execModes;
		std::vector<uint32_t> m_decorations;
		std::vector<uint32_t> m_typesConstsGlobals;
		std::vector<uint32_t> m_localVars;
		std::vector<uint32_t> m_body;

		// Type/const intern caches
		SpvId m_typeVoid{ 0 };
		SpvId m_typeBool{ 0 };
		SpvId m_typeF32{ 0 };
		SpvId m_typeI32{ 0 };
		SpvId m_typeU32{ 0 };
		SpvId m_constTrue{ 0 };
		SpvId m_constFalse{ 0 };

		std::unordered_map<uint64_t, SpvId> m_vecTypes;
		std::unordered_map<uint64_t, SpvId> m_ptrTypes;
		std::unordered_map<uint64_t, SpvId> m_imageTypes;
		std::unordered_map<SpvId, SpvId> m_sampledImageTypes;
		std::unordered_map<uint32_t, SpvId> m_constF32;
		std::unordered_map<uint32_t, SpvId> m_constI32;
		std::unordered_map<uint32_t, SpvId> m_constU32;
	};
}
