#include "Cafe/HW/Latte/SpirvTranslator/ScalarSsaIR.h"

#include <algorithm>
#include <cmath>

namespace LatteSpirv
{
	static uint32_t FloatToBits(float f)
	{
		uint32_t u = 0;
		std::memcpy(&u, &f, sizeof(u));
		return u;
	}

	static float BitsToFloat(uint32_t u)
	{
		float f = 0.0f;
		std::memcpy(&f, &u, sizeof(f));
		return f;
	}

	ScalarSsaModule::ScalarSsaModule()
	{
		m_insts.reserve(1024);
		m_localVars.reserve(64);
	}

	SsaId ScalarSsaModule::EmitRaw(const IrInst& inst)
	{
		SsaId id = static_cast<SsaId>(m_insts.size());
		m_insts.push_back(inst);
		return id;
	}

	SsaId ScalarSsaModule::ConstF32(float v)
	{
		return ConstF32Bits(FloatToBits(v));
	}

	SsaId ScalarSsaModule::ConstF32Bits(uint32_t bits)
	{
		auto it = m_constF32.find(bits);
		if (it != m_constF32.end())
			return it->second;
		IrInst inst{};
		inst.op = IrOp::ConstF32;
		inst.type = ValType::F32;
		inst.imm0 = bits;
		SsaId id = EmitRaw(inst);
		m_constF32.emplace(bits, id);
		return id;
	}

	SsaId ScalarSsaModule::ConstI32(int32_t v)
	{
		uint32_t bits = static_cast<uint32_t>(v);
		auto it = m_constI32.find(bits);
		if (it != m_constI32.end())
			return it->second;
		IrInst inst{};
		inst.op = IrOp::ConstI32;
		inst.type = ValType::I32;
		inst.imm0 = bits;
		SsaId id = EmitRaw(inst);
		m_constI32.emplace(bits, id);
		return id;
	}

	SsaId ScalarSsaModule::ConstU32(uint32_t v)
	{
		auto it = m_constU32.find(v);
		if (it != m_constU32.end())
			return it->second;
		IrInst inst{};
		inst.op = IrOp::ConstU32;
		inst.type = ValType::U32;
		inst.imm0 = v;
		SsaId id = EmitRaw(inst);
		m_constU32.emplace(v, id);
		return id;
	}

	SsaId ScalarSsaModule::ConstBool(bool v)
	{
		if (v)
		{
			if (m_constTrue == kInvalidSsa)
			{
				IrInst inst{};
				inst.op = IrOp::ConstBool;
				inst.type = ValType::Bool;
				inst.imm0 = 1;
				m_constTrue = EmitRaw(inst);
			}
			return m_constTrue;
		}
		else
		{
			if (m_constFalse == kInvalidSsa)
			{
				IrInst inst{};
				inst.op = IrOp::ConstBool;
				inst.type = ValType::Bool;
				inst.imm0 = 0;
				m_constFalse = EmitRaw(inst);
			}
			return m_constFalse;
		}
	}

	uint32_t ScalarSsaModule::AllocLocalVar(ValType type, uint32_t initBits)
	{
		uint32_t id = static_cast<uint32_t>(m_localVars.size());
		m_localVars.push_back({ type, initBits, false });
		return id;
	}

	SsaId ScalarSsaModule::EmitVarLoad(uint32_t varId)
	{
		IrInst inst{};
		inst.op = IrOp::VarLoad;
		inst.type = m_localVars[varId].type;
		inst.imm0 = varId;
		return EmitRaw(inst);
	}

	void ScalarSsaModule::EmitVarStore(uint32_t varId, SsaId val)
	{
		if (TypeOf(val) != m_localVars[varId].type)
			val = Bitcast(val, m_localVars[varId].type);
		IrInst inst{};
		inst.op = IrOp::VarStore;
		inst.type = ValType::Void;
		inst.imm0 = varId;
		inst.numArgs = 1;
		inst.args[0] = val;
		EmitRaw(inst);
	}

	bool ScalarSsaModule::IsConst(SsaId id) const
	{
		auto op = m_insts[id].op;
		return op == IrOp::ConstF32 || op == IrOp::ConstI32 || op == IrOp::ConstU32 || op == IrOp::ConstBool;
	}

	bool ScalarSsaModule::IsConstBool(SsaId id, bool& outVal) const
	{
		if (m_insts[id].op != IrOp::ConstBool)
			return false;
		outVal = (m_insts[id].imm0 != 0);
		return true;
	}

	bool ScalarSsaModule::IsConstF32(SsaId id, float& outVal) const
	{
		if (m_insts[id].op != IrOp::ConstF32)
			return false;
		outVal = BitsToFloat(m_insts[id].imm0);
		return true;
	}

	bool ScalarSsaModule::IsConstI32(SsaId id, int32_t& outVal) const
	{
		if (m_insts[id].op != IrOp::ConstI32)
			return false;
		outVal = static_cast<int32_t>(m_insts[id].imm0);
		return true;
	}

	bool ScalarSsaModule::IsConstU32(SsaId id, uint32_t& outVal) const
	{
		if (m_insts[id].op != IrOp::ConstU32)
			return false;
		outVal = m_insts[id].imm0;
		return true;
	}

	SsaId ScalarSsaModule::Bitcast(SsaId val, ValType targetType)
	{
		if (m_insts[val].type == targetType)
			return val;

		// Constant bitcast folding
		const IrInst& src = m_insts[val];
		if (src.op == IrOp::ConstF32 || src.op == IrOp::ConstI32 || src.op == IrOp::ConstU32)
		{
			uint32_t bits = src.imm0;
			if (targetType == ValType::F32)
				return ConstF32Bits(bits);
			if (targetType == ValType::I32)
				return ConstI32(static_cast<int32_t>(bits));
			if (targetType == ValType::U32)
				return ConstU32(bits);
		}

		// Cancel chained bitcasts: Bitcast(Bitcast(x)) -> x or Bitcast(x)
		if (src.op == IrOp::Bitcast)
		{
			SsaId inner = src.args[0];
			if (m_insts[inner].type == targetType)
				return inner;
			val = inner;
		}

		IrInst inst{};
		inst.op = IrOp::Bitcast;
		inst.type = targetType;
		inst.numArgs = 1;
		inst.args[0] = val;
		return EmitRaw(inst);
	}

	SsaId ScalarSsaModule::EmitUnary(IrOp op, ValType type, SsaId a)
	{
		const IrInst& ia = m_insts[a];
		// Algebraic & constant folding
		if (op == IrOp::FNeg)
		{
			if (ia.op == IrOp::ConstF32)
				return ConstF32Bits(ia.imm0 ^ 0x80000000u);
			if (ia.op == IrOp::FNeg)
				return ia.args[0];
		}
		else if (op == IrOp::FAbs)
		{
			if (ia.op == IrOp::ConstF32)
				return ConstF32Bits(ia.imm0 & 0x7FFFFFFFu);
			if (ia.op == IrOp::FAbs)
				return a;
			if (ia.op == IrOp::FNeg)
				a = ia.args[0];
		}
		else if (op == IrOp::LogNot)
		{
			if (ia.op == IrOp::ConstBool)
				return ConstBool(ia.imm0 == 0);
			if (ia.op == IrOp::LogNot)
				return ia.args[0];
		}
		else if (op == IrOp::BitNot)
		{
			if (ia.op == IrOp::ConstI32)
				return ConstI32(~static_cast<int32_t>(ia.imm0));
			if (ia.op == IrOp::ConstU32)
				return ConstU32(~ia.imm0);
			if (ia.op == IrOp::BitNot)
				return ia.args[0];
		}
		else if (op == IrOp::I32ToF32 && ia.op == IrOp::ConstI32)
		{
			return ConstF32(static_cast<float>(static_cast<int32_t>(ia.imm0)));
		}
		else if (op == IrOp::U32ToF32 && ia.op == IrOp::ConstU32)
		{
			return ConstF32(static_cast<float>(ia.imm0));
		}

		IrInst inst{};
		inst.op = op;
		inst.type = type;
		inst.numArgs = 1;
		inst.args[0] = a;
		return EmitRaw(inst);
	}

	SsaId ScalarSsaModule::EmitBinary(IrOp op, ValType type, SsaId a, SsaId b)
	{
		// Boolean simplifications
		if (op == IrOp::LogAnd)
		{
			bool ba = false, bb = false;
			if (IsConstBool(a, ba))
				return ba ? b : ConstBool(false);
			if (IsConstBool(b, bb))
				return bb ? a : ConstBool(false);
			if (a == b)
				return a;
		}
		else if (op == IrOp::LogOr)
		{
			bool ba = false, bb = false;
			if (IsConstBool(a, ba))
				return ba ? ConstBool(true) : b;
			if (IsConstBool(b, bb))
				return bb ? ConstBool(true) : a;
			if (a == b)
				return a;
		}
		// Float constant folding & identities
		else if (op == IrOp::FAdd || op == IrOp::FSub || op == IrOp::FMul || op == IrOp::FDiv)
		{
			float fa = 0.0f, fb = 0.0f;
			bool ca = IsConstF32(a, fa);
			bool cb = IsConstF32(b, fb);
			if (ca && cb)
			{
				if (op == IrOp::FAdd) return ConstF32(fa + fb);
				if (op == IrOp::FSub) return ConstF32(fa - fb);
				if (op == IrOp::FMul) return ConstF32(fa * fb);
				if (op == IrOp::FDiv && fb != 0.0f) return ConstF32(fa / fb);
			}
			if (op == IrOp::FMul)
			{
				if (ca && fa == 1.0f) return b;
				if (cb && fb == 1.0f) return a;
				if (ca && fa == -1.0f) return EmitUnary(IrOp::FNeg, ValType::F32, b);
				if (cb && fb == -1.0f) return EmitUnary(IrOp::FNeg, ValType::F32, a);
			}
		}
		// Integer constant folding & identities
		else if (op == IrOp::IAdd || op == IrOp::ISub || op == IrOp::IMul ||
			op == IrOp::BitAnd || op == IrOp::BitOr || op == IrOp::BitXor ||
			op == IrOp::Shl || op == IrOp::LShr || op == IrOp::AShr)
		{
			const IrInst& ia = m_insts[a];
			const IrInst& ib = m_insts[b];
			bool ca = (ia.op == IrOp::ConstI32 || ia.op == IrOp::ConstU32);
			bool cb = (ib.op == IrOp::ConstI32 || ib.op == IrOp::ConstU32);
			if (ca && cb)
			{
				uint32_t ua = ia.imm0, ub = ib.imm0;
				uint32_t res = 0;
				switch (op)
				{
				case IrOp::IAdd: res = ua + ub; break;
				case IrOp::ISub: res = ua - ub; break;
				case IrOp::IMul: res = ua * ub; break;
				case IrOp::BitAnd: res = ua & ub; break;
				case IrOp::BitOr: res = ua | ub; break;
				case IrOp::BitXor: res = ua ^ ub; break;
				case IrOp::Shl: res = ua << (ub & 31u); break;
				case IrOp::LShr: res = ua >> (ub & 31u); break;
				case IrOp::AShr: res = static_cast<uint32_t>(static_cast<int32_t>(ua) >> (ub & 31u)); break;
				default: break;
				}
				return (type == ValType::U32) ? ConstU32(res) : ConstI32(static_cast<int32_t>(res));
			}
			if (op == IrOp::IAdd)
			{
				if (ca && ia.imm0 == 0) return b;
				if (cb && ib.imm0 == 0) return a;
			}
			else if (op == IrOp::ISub)
			{
				if (cb && ib.imm0 == 0) return a;
			}
			else if (op == IrOp::BitAnd)
			{
				if ((ca && ia.imm0 == 0) || (cb && ib.imm0 == 0))
					return (type == ValType::U32) ? ConstU32(0) : ConstI32(0);
				if (ca && ia.imm0 == 0xFFFFFFFFu) return b;
				if (cb && ib.imm0 == 0xFFFFFFFFu) return a;
			}
			else if (op == IrOp::BitOr)
			{
				if (ca && ia.imm0 == 0) return b;
				if (cb && ib.imm0 == 0) return a;
			}
			else if (op == IrOp::Shl || op == IrOp::LShr || op == IrOp::AShr)
			{
				if (cb && (ib.imm0 & 31u) == 0) return a;
			}
		}

		IrInst inst{};
		inst.op = op;
		inst.type = type;
		inst.numArgs = 2;
		inst.args[0] = a;
		inst.args[1] = b;
		return EmitRaw(inst);
	}

	SsaId ScalarSsaModule::EmitTernary(IrOp op, ValType type, SsaId a, SsaId b, SsaId c)
	{
		IrInst inst{};
		inst.op = op;
		inst.type = type;
		inst.numArgs = 3;
		inst.args[0] = a;
		inst.args[1] = b;
		inst.args[2] = c;
		return EmitRaw(inst);
	}

	SsaId ScalarSsaModule::EmitSelect(SsaId cond, SsaId trueVal, SsaId falseVal)
	{
		bool cb = false;
		if (IsConstBool(cond, cb))
			return cb ? trueVal : falseVal;
		if (trueVal == falseVal)
			return trueVal;
		if (TypeOf(falseVal) != TypeOf(trueVal))
			falseVal = Bitcast(falseVal, TypeOf(trueVal));
		return EmitTernary(IrOp::Select, TypeOf(trueVal), cond, trueVal, falseVal);
	}

	SsaId ScalarSsaModule::EmitFMulNonIEEE(SsaId a, SsaId b, bool strictMul)
	{
		float fa = 0.0f, fb = 0.0f;
		bool ca = IsConstF32(a, fa);
		bool cb = IsConstF32(b, fb);
		if ((ca && fa == 0.0f) || (cb && fb == 0.0f))
			return ConstF32(0.0f);
		if (ca && cb)
			return ConstF32(fa * fb);
		// If either operand is a known finite non-zero constant, standard IEEE mul matches non-IEEE
		if (!strictMul || (ca && std::isfinite(fa)) || (cb && std::isfinite(fb)))
			return EmitBinary(IrOp::FMul, ValType::F32, a, b);

		SsaId zero = ConstF32(0.0f);
		SsaId aIsZero = EmitBinary(IrOp::FOEq, ValType::Bool, a, zero);
		SsaId bIsZero = EmitBinary(IrOp::FOEq, ValType::Bool, b, zero);
		SsaId anyZero = EmitBinary(IrOp::LogOr, ValType::Bool, aIsZero, bIsZero);
		SsaId prod = EmitBinary(IrOp::FMul, ValType::F32, a, b);
		return EmitSelect(anyZero, zero, prod);
	}

	void ScalarSsaModule::RunDCE()
	{
		const size_t n = m_insts.size();
		for (auto& inst : m_insts)
			inst.live = false;
		for (auto& lv : m_localVars)
			lv.used = false;

		// Pass 1: mark side-effecting roots (excluding VarStore until we know which local vars are read)
		auto markCoreRoots = [&]() {
			for (size_t i = 0; i < n; i++)
			{
				auto op = m_insts[i].op;
				if (op == IrOp::StorePosition || op == IrOp::StorePointSize ||
					op == IrOp::StoreVsVarying || op == IrOp::StorePixelColor ||
					op == IrOp::StoreFragDepth || op == IrOp::StoreStreamout ||
					op == IrOp::DiscardIf ||
					op == IrOp::If || op == IrOp::Else || op == IrOp::EndIf ||
					op == IrOp::LoopBegin || op == IrOp::LoopBreakIf || op == IrOp::LoopEnd)
				{
					m_insts[i].live = true;
				}
			}
		};

		markCoreRoots();

		// Iterate backward until fixed point on LocalVar liveness (usually 1-2 iterations)
		bool changed = true;
		while (changed)
		{
			changed = false;
			for (size_t i = n; i-- > 0;)
			{
				IrInst& inst = m_insts[i];
				if (inst.op == IrOp::VarStore && !inst.live && m_localVars[inst.imm0].used)
				{
					inst.live = true;
					changed = true;
				}
				if (!inst.live)
					continue;
				if (inst.op == IrOp::VarLoad && !m_localVars[inst.imm0].used)
				{
					m_localVars[inst.imm0].used = true;
					changed = true;
				}
				for (uint8_t a = 0; a < inst.numArgs; a++)
				{
					SsaId arg = inst.args[a];
					if (arg != kInvalidSsa && !m_insts[arg].live)
					{
						m_insts[arg].live = true;
						changed = true;
					}
				}
			}
		}
	}
}
