#pragma once

#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace LatteSpirv
{
	using SsaId = uint32_t;
	static constexpr SsaId kInvalidSsa = 0xFFFFFFFFu;

	enum class ValType : uint8_t
	{
		Void = 0,
		F32,
		I32,
		U32,
		Bool,
	};

	enum class IrOp : uint8_t
	{
		// Constants
		ConstF32,
		ConstI32,
		ConstU32,
		ConstBool,

		// Bitcasts (same 32-bit width)
		Bitcast,

		// Numeric conversions
		F32ToI32,
		F32ToU32,
		I32ToF32,
		U32ToF32,

		// Float ALU
		FAdd,
		FSub,
		FMul,
		FDiv,
		FNeg,
		FAbs,
		FMin,
		FMax,
		FClamp, // (x, lo, hi)
		FFloor,
		FFract,
		FTrunc,
		FRoundEven,
		FExp2,
		FLog2,
		FSqrt,
		FSin,
		FCos,
		FIsInf,
		UnpackHalf2x16Lo, // unpackHalf2x16(u).x
		UnpackHalf2x16Hi, // unpackHalf2x16(u).y

		// Integer ALU
		IAdd,
		ISub,
		IMul,
		BitAnd,
		BitOr,
		BitXor,
		BitNot,
		Shl,
		LShr,
		AShr,
		SMin,
		SMax,
		UMin,
		UMax,
		BitFieldSExtract, // (baseI32, offsetU32, countU32)

		// Comparisons -> Bool
		FOEq,
		FONe,
		FOLt,
		FOLe,
		FOGt,
		FOGe,
		IEq,
		INe,
		SLt,
		SLe,
		SGt,
		SGe,
		ULt,
		ULe,
		UGt,
		UGe,

		// Boolean logic & Select
		LogAnd,
		LogOr,
		LogNot,
		Select, // (condBool, trueVal, falseVal)

		// Local scalar variables (Function storage class)
		VarLoad,  // imm0 = varId
		VarStore, // imm0 = varId, args[0] = val

		// Shader inputs & uniforms (scalar results)
		LoadBuiltinVertexId,    // I32
		LoadBuiltinInstanceId,  // I32
		LoadBuiltinFragCoord,   // F32, imm0 = chan (0..3)
		LoadBuiltinPointCoord,  // F32, imm0 = chan (0..1)
		LoadBuiltinFrontFacing, // Bool
		LoadVertexAttr,         // U32, imm0 = attrSlotIdx, imm1 = chan (0..3)
		LoadPsVarying,          // F32, imm0 = psVaryingSlotIdx, imm1 = chan (0..3)
		LoadUniformBlockScalar, // imm0 = memberIdx, imm1 = arrayIdxOrChan, imm2 = chan (if array), args[0] = dynamicIdx (or kInvalidSsa)
		LoadCbankScalar,        // F32, imm0 = cbankIdx, imm1 = staticOffset, imm2 = chan, args[0] = dynamicIdx (or kInvalidSsa)

		// Texture sampling: emits 4-component fetch into temp vec4 (represented as 4-channel tuple op + ExtractTexChan)
		TexSample,       // imm0 = texUnit, imm1 = packedFlags(op, dim, hasOffset), imm2 = packedOffset(ox,oy,oz), args = coords/lod (up to 4)
		TexExtractChan,  // F32, args[0] = TexSample id, imm0 = chan (0..3)
		TexQueryLevels,  // I32, imm0 = texUnit
		TexQuerySize,    // I32, imm0 = texUnit, imm1 = chan (0..2), args[0] = mipI32

		// Shader outputs & side effects
		StorePosition,      // args = (x, y, z, w) F32
		StorePointSize,     // args[0] = F32
		StoreVsVarying,     // imm0 = vsVaryingSlotIdx, imm1 = chan (0..3), args[0] = F32
		StorePixelColor,    // imm0 = targetIdx (0..7), args = (r, g, b, a) F32
		StoreFragDepth,     // args[0] = F32
		StoreStreamout,     // args[0] = indexI32, args[1] = valI32
		DiscardIf,          // args[0] = condBool

		// Structured control flow
		If,        // args[0] = condBool
		Else,
		EndIf,
		LoopBegin,
		LoopBreakIf, // args[0] = condBool
		LoopEnd,
	};

	enum class TexOpKind : uint8_t
	{
		SampleImplicit = 0, // texture(sampler, coord)
		SampleLod = 1,      // textureLod(sampler, coord, lod)
		SampleBias = 2,     // texture(sampler, coord, bias)
		Gather = 3,         // textureGather(sampler, coord)
	};

	struct IrInst
	{
		IrOp op{ IrOp::ConstF32 };
		ValType type{ ValType::Void };
		bool live{ false };
		uint8_t numArgs{ 0 };
		uint32_t imm0{ 0 };
		uint32_t imm1{ 0 };
		uint32_t imm2{ 0 };
		SsaId args[4]{ kInvalidSsa, kInvalidSsa, kInvalidSsa, kInvalidSsa };
	};

	struct LocalVarDesc
	{
		ValType type{ ValType::F32 };
		uint32_t initBits{ 0 }; // bit pattern for initial constant (0.0f / 0 / false)
		bool used{ false };
	};

	class ScalarSsaModule
	{
	public:
		ScalarSsaModule();

		// Constants (always globally interned)
		SsaId ConstF32(float v);
		SsaId ConstF32Bits(uint32_t bits);
		SsaId ConstI32(int32_t v);
		SsaId ConstU32(uint32_t v);
		SsaId ConstBool(bool v);

		// Local variables
		uint32_t AllocLocalVar(ValType type, uint32_t initBits = 0);
		SsaId EmitVarLoad(uint32_t varId);
		void EmitVarStore(uint32_t varId, SsaId val);

		// Conversions & Bitcasts (with automatic folding & cancellation)
		SsaId Bitcast(SsaId val, ValType targetType);
		SsaId AsF32(SsaId val) { return Bitcast(val, ValType::F32); }
		SsaId AsI32(SsaId val) { return Bitcast(val, ValType::I32); }
		SsaId AsU32(SsaId val) { return Bitcast(val, ValType::U32); }

		// Typed instruction builders (with algebraic + constant folding)
		SsaId EmitUnary(IrOp op, ValType type, SsaId a);
		SsaId EmitBinary(IrOp op, ValType type, SsaId a, SsaId b);
		SsaId EmitTernary(IrOp op, ValType type, SsaId a, SsaId b, SsaId c);
		SsaId EmitSelect(SsaId cond, SsaId trueVal, SsaId falseVal);
		SsaId EmitFMulNonIEEE(SsaId a, SsaId b, bool strictMul);

		// Generic raw emitter for loads/stores/tex/control flow
		SsaId EmitRaw(const IrInst& inst);

		// Queries
		const IrInst& Get(SsaId id) const { return m_insts[id]; }
		ValType TypeOf(SsaId id) const { return m_insts[id].type; }
		bool IsConst(SsaId id) const;
		bool IsConstBool(SsaId id, bool& outVal) const;
		bool IsConstF32(SsaId id, float& outVal) const;
		bool IsConstI32(SsaId id, int32_t& outVal) const;
		bool IsConstU32(SsaId id, uint32_t& outVal) const;

		const std::vector<IrInst>& Insts() const { return m_insts; }
		const std::vector<LocalVarDesc>& LocalVars() const { return m_localVars; }

		// Run backward Dead Code Elimination + unused LocalVar pruning
		void RunDCE();

	private:
		std::vector<IrInst> m_insts;
		std::vector<LocalVarDesc> m_localVars;
		std::unordered_map<uint32_t, SsaId> m_constF32;
		std::unordered_map<uint32_t, SsaId> m_constI32;
		std::unordered_map<uint32_t, SsaId> m_constU32;
		SsaId m_constTrue{ kInvalidSsa };
		SsaId m_constFalse{ kInvalidSsa };
	};
}
