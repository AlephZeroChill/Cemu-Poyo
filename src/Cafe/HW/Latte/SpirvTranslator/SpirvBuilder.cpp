#include "Cafe/HW/Latte/SpirvTranslator/SpirvBuilder.h"

#include <algorithm>

namespace LatteSpirv
{
	SpirvBuilder::SpirvBuilder()
	{
		m_glslStd450Id = AllocId();
		m_mainFuncId = AllocId();
		m_mainEntryLabel = AllocId();
		m_capabilities.push_back(spv::CapabilityShader);
		m_decorations.reserve(256);
		m_typesConstsGlobals.reserve(512);
		m_localVars.reserve(128);
		m_body.reserve(4096);
	}

	void SpirvBuilder::SetExecutionModel(spv::ExecutionModel model)
	{
		m_execModel = model;
	}

	void SpirvBuilder::AddCapability(spv::Capability cap)
	{
		if (std::find(m_capabilities.begin(), m_capabilities.end(), cap) == m_capabilities.end())
			m_capabilities.push_back(cap);
	}

	void SpirvBuilder::AddExtension(std::string_view ext)
	{
		for (const auto& existing : m_extensions)
		{
			if (existing == ext)
				return;
		}
		m_extensions.emplace_back(ext);
	}

	void SpirvBuilder::AddExecutionMode(spv::ExecutionMode mode)
	{
		PushOp(m_execModes, spv::OpExecutionMode, { m_mainFuncId, static_cast<uint32_t>(mode) });
	}

	void SpirvBuilder::AddExecutionModeLiteral(spv::ExecutionMode mode, uint32_t literal)
	{
		PushOp(m_execModes, spv::OpExecutionMode, { m_mainFuncId, static_cast<uint32_t>(mode), literal });
	}

	void SpirvBuilder::PushOp(std::vector<uint32_t>& buf, spv::Op op, std::initializer_list<uint32_t> words)
	{
		uint32_t wordCount = static_cast<uint32_t>(words.size()) + 1u;
		buf.push_back((wordCount << 16) | static_cast<uint32_t>(op));
		buf.insert(buf.end(), words.begin(), words.end());
	}

	void SpirvBuilder::PushOpVec(std::vector<uint32_t>& buf, spv::Op op, const std::vector<uint32_t>& words)
	{
		uint32_t wordCount = static_cast<uint32_t>(words.size()) + 1u;
		buf.push_back((wordCount << 16) | static_cast<uint32_t>(op));
		buf.insert(buf.end(), words.begin(), words.end());
	}

	void SpirvBuilder::PushString(std::vector<uint32_t>& buf, std::string_view s)
	{
		size_t byteLen = s.size() + 1; // include null terminator
		size_t wordLen = (byteLen + 3) / 4;
		size_t base = buf.size();
		buf.resize(base + wordLen, 0u);
		if (!s.empty())
			std::memcpy(buf.data() + base, s.data(), s.size());
	}

	SpvId SpirvBuilder::TypeVoid()
	{
		if (!m_typeVoid)
		{
			m_typeVoid = AllocId();
			PushOp(m_typesConstsGlobals, spv::OpTypeVoid, { m_typeVoid });
		}
		return m_typeVoid;
	}

	SpvId SpirvBuilder::TypeBool()
	{
		if (!m_typeBool)
		{
			m_typeBool = AllocId();
			PushOp(m_typesConstsGlobals, spv::OpTypeBool, { m_typeBool });
		}
		return m_typeBool;
	}

	SpvId SpirvBuilder::TypeF32()
	{
		if (!m_typeF32)
		{
			m_typeF32 = AllocId();
			PushOp(m_typesConstsGlobals, spv::OpTypeFloat, { m_typeF32, 32 });
		}
		return m_typeF32;
	}

	SpvId SpirvBuilder::TypeI32()
	{
		if (!m_typeI32)
		{
			m_typeI32 = AllocId();
			PushOp(m_typesConstsGlobals, spv::OpTypeInt, { m_typeI32, 32, 1 });
		}
		return m_typeI32;
	}

	SpvId SpirvBuilder::TypeU32()
	{
		if (!m_typeU32)
		{
			m_typeU32 = AllocId();
			PushOp(m_typesConstsGlobals, spv::OpTypeInt, { m_typeU32, 32, 0 });
		}
		return m_typeU32;
	}

	SpvId SpirvBuilder::TypeVec(SpvId elemType, uint32_t count)
	{
		uint64_t key = (static_cast<uint64_t>(elemType) << 8) | count;
		auto it = m_vecTypes.find(key);
		if (it != m_vecTypes.end())
			return it->second;
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpTypeVector, { id, elemType, count });
		m_vecTypes.emplace(key, id);
		return id;
	}

	SpvId SpirvBuilder::TypeArray(SpvId elemType, uint32_t length, uint32_t arrayStride)
	{
		SpvId lenConst = ConstU32(length);
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpTypeArray, { id, elemType, lenConst });
		if (arrayStride != 0)
			DecorateLiteral(id, spv::DecorationArrayStride, arrayStride);
		return id;
	}

	SpvId SpirvBuilder::TypeRuntimeArray(SpvId elemType, uint32_t arrayStride)
	{
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpTypeRuntimeArray, { id, elemType });
		if (arrayStride != 0)
			DecorateLiteral(id, spv::DecorationArrayStride, arrayStride);
		return id;
	}

	SpvId SpirvBuilder::TypeStruct(const std::vector<SpvId>& memberTypes)
	{
		SpvId id = AllocId();
		std::vector<uint32_t> words;
		words.reserve(1 + memberTypes.size());
		words.push_back(id);
		words.insert(words.end(), memberTypes.begin(), memberTypes.end());
		PushOpVec(m_typesConstsGlobals, spv::OpTypeStruct, words);
		return id;
	}

	SpvId SpirvBuilder::TypePointer(spv::StorageClass sc, SpvId pointeeType)
	{
		uint64_t key = (static_cast<uint64_t>(sc) << 32) | pointeeType;
		auto it = m_ptrTypes.find(key);
		if (it != m_ptrTypes.end())
			return it->second;
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpTypePointer, { id, static_cast<uint32_t>(sc), pointeeType });
		m_ptrTypes.emplace(key, id);
		return id;
	}

	SpvId SpirvBuilder::TypeImage(SpvId sampledType, spv::Dim dim, uint32_t depth, uint32_t arrayed, uint32_t ms, uint32_t sampled, spv::ImageFormat fmt)
	{
		uint64_t key = static_cast<uint64_t>(sampledType)
			| (static_cast<uint64_t>(dim) << 24)
			| (static_cast<uint64_t>(depth) << 30)
			| (static_cast<uint64_t>(arrayed) << 33)
			| (static_cast<uint64_t>(ms) << 36)
			| (static_cast<uint64_t>(sampled) << 39)
			| (static_cast<uint64_t>(fmt) << 44);
		auto it = m_imageTypes.find(key);
		if (it != m_imageTypes.end())
			return it->second;
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpTypeImage, {
			id, sampledType, static_cast<uint32_t>(dim), depth, arrayed, ms, sampled, static_cast<uint32_t>(fmt)
		});
		m_imageTypes.emplace(key, id);
		return id;
	}

	SpvId SpirvBuilder::TypeSampledImage(SpvId imageType)
	{
		auto it = m_sampledImageTypes.find(imageType);
		if (it != m_sampledImageTypes.end())
			return it->second;
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpTypeSampledImage, { id, imageType });
		m_sampledImageTypes.emplace(imageType, id);
		return id;
	}

	SpvId SpirvBuilder::ConstBool(bool v)
	{
		SpvId bt = TypeBool();
		if (v)
		{
			if (!m_constTrue)
			{
				m_constTrue = AllocId();
				PushOp(m_typesConstsGlobals, spv::OpConstantTrue, { bt, m_constTrue });
			}
			return m_constTrue;
		}
		else
		{
			if (!m_constFalse)
			{
				m_constFalse = AllocId();
				PushOp(m_typesConstsGlobals, spv::OpConstantFalse, { bt, m_constFalse });
			}
			return m_constFalse;
		}
	}

	SpvId SpirvBuilder::ConstF32(float v)
	{
		uint32_t bits = 0;
		std::memcpy(&bits, &v, sizeof(bits));
		return ConstF32Bits(bits);
	}

	SpvId SpirvBuilder::ConstF32Bits(uint32_t bits)
	{
		auto it = m_constF32.find(bits);
		if (it != m_constF32.end())
			return it->second;
		SpvId ft = TypeF32();
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpConstant, { ft, id, bits });
		m_constF32.emplace(bits, id);
		return id;
	}

	SpvId SpirvBuilder::ConstI32(int32_t v)
	{
		uint32_t bits = static_cast<uint32_t>(v);
		auto it = m_constI32.find(bits);
		if (it != m_constI32.end())
			return it->second;
		SpvId itype = TypeI32();
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpConstant, { itype, id, bits });
		m_constI32.emplace(bits, id);
		return id;
	}

	SpvId SpirvBuilder::ConstU32(uint32_t v)
	{
		auto it = m_constU32.find(v);
		if (it != m_constU32.end())
			return it->second;
		SpvId utype = TypeU32();
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpConstant, { utype, id, v });
		m_constU32.emplace(v, id);
		return id;
	}

	SpvId SpirvBuilder::ConstComposite(SpvId compositeType, const std::vector<SpvId>& constituents)
	{
		SpvId id = AllocId();
		std::vector<uint32_t> words;
		words.reserve(2 + constituents.size());
		words.push_back(compositeType);
		words.push_back(id);
		words.insert(words.end(), constituents.begin(), constituents.end());
		PushOpVec(m_typesConstsGlobals, spv::OpConstantComposite, words);
		return id;
	}

	void SpirvBuilder::Decorate(SpvId target, spv::Decoration dec)
	{
		PushOp(m_decorations, spv::OpDecorate, { target, static_cast<uint32_t>(dec) });
	}

	void SpirvBuilder::DecorateLiteral(SpvId target, spv::Decoration dec, uint32_t literal)
	{
		PushOp(m_decorations, spv::OpDecorate, { target, static_cast<uint32_t>(dec), literal });
	}

	void SpirvBuilder::MemberDecorate(SpvId structType, uint32_t member, spv::Decoration dec)
	{
		PushOp(m_decorations, spv::OpMemberDecorate, { structType, member, static_cast<uint32_t>(dec) });
	}

	void SpirvBuilder::MemberDecorateLiteral(SpvId structType, uint32_t member, spv::Decoration dec, uint32_t literal)
	{
		PushOp(m_decorations, spv::OpMemberDecorate, { structType, member, static_cast<uint32_t>(dec), literal });
	}

	SpvId SpirvBuilder::AddGlobalVariable(SpvId pointeeType, spv::StorageClass sc, bool addToEntryPointInterface)
	{
		SpvId ptrType = TypePointer(sc, pointeeType);
		SpvId id = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpVariable, { ptrType, id, static_cast<uint32_t>(sc) });
		if (addToEntryPointInterface)
			m_interfaceVars.push_back(id);
		return id;
	}

	SpvId SpirvBuilder::AddLocalVariable(SpvId pointeeType, SpvId initializer)
	{
		SpvId ptrType = TypePointer(spv::StorageClassFunction, pointeeType);
		SpvId id = AllocId();
		if (initializer != 0)
			PushOp(m_localVars, spv::OpVariable, { ptrType, id, static_cast<uint32_t>(spv::StorageClassFunction), initializer });
		else
			PushOp(m_localVars, spv::OpVariable, { ptrType, id, static_cast<uint32_t>(spv::StorageClassFunction) });
		return id;
	}

	void SpirvBuilder::BeginMainFunction()
	{
		m_blockTerminated = false;
	}

	void SpirvBuilder::EndMainFunction()
	{
		if (!m_blockTerminated)
			EmitReturn();
	}

	void SpirvBuilder::EmitLabel(SpvId labelId)
	{
		PushOp(m_body, spv::OpLabel, { labelId });
		m_blockTerminated = false;
	}

	void SpirvBuilder::EmitOp(spv::Op op, std::initializer_list<uint32_t> words)
	{
		if (m_blockTerminated)
			return;
		PushOp(m_body, op, words);
	}

	SpvId SpirvBuilder::EmitOpRes(spv::Op op, SpvId resultType, std::initializer_list<uint32_t> operands)
	{
		SpvId id = AllocId();
		if (m_blockTerminated)
			return id;
		uint32_t wordCount = static_cast<uint32_t>(operands.size()) + 3u;
		m_body.push_back((wordCount << 16) | static_cast<uint32_t>(op));
		m_body.push_back(resultType);
		m_body.push_back(id);
		m_body.insert(m_body.end(), operands.begin(), operands.end());
		return id;
	}

	SpvId SpirvBuilder::EmitOpResVec(spv::Op op, SpvId resultType, const std::vector<uint32_t>& operands)
	{
		SpvId id = AllocId();
		if (m_blockTerminated)
			return id;
		uint32_t wordCount = static_cast<uint32_t>(operands.size()) + 3u;
		m_body.push_back((wordCount << 16) | static_cast<uint32_t>(op));
		m_body.push_back(resultType);
		m_body.push_back(id);
		m_body.insert(m_body.end(), operands.begin(), operands.end());
		return id;
	}

	SpvId SpirvBuilder::EmitGlslExt(SpvId resultType, GlslStd450 extOp, std::initializer_list<SpvId> operands)
	{
		SpvId id = AllocId();
		if (m_blockTerminated)
			return id;
		uint32_t wordCount = static_cast<uint32_t>(operands.size()) + 5u;
		m_body.push_back((wordCount << 16) | static_cast<uint32_t>(spv::OpExtInst));
		m_body.push_back(resultType);
		m_body.push_back(id);
		m_body.push_back(m_glslStd450Id);
		m_body.push_back(static_cast<uint32_t>(extOp));
		m_body.insert(m_body.end(), operands.begin(), operands.end());
		return id;
	}

	void SpirvBuilder::EmitSelectionMerge(SpvId mergeLabel)
	{
		if (m_blockTerminated)
			return;
		PushOp(m_body, spv::OpSelectionMerge, { mergeLabel, spv::SelectionControlMaskNone });
	}

	void SpirvBuilder::EmitLoopMerge(SpvId mergeLabel, SpvId continueLabel, uint32_t loopControl)
	{
		if (m_blockTerminated)
			return;
		PushOp(m_body, spv::OpLoopMerge, { mergeLabel, continueLabel, loopControl });
	}

	void SpirvBuilder::EmitBranch(SpvId targetLabel)
	{
		if (m_blockTerminated)
			return;
		PushOp(m_body, spv::OpBranch, { targetLabel });
		m_blockTerminated = true;
	}

	void SpirvBuilder::EmitBranchConditional(SpvId cond, SpvId trueLabel, SpvId falseLabel)
	{
		if (m_blockTerminated)
			return;
		PushOp(m_body, spv::OpBranchConditional, { cond, trueLabel, falseLabel });
		m_blockTerminated = true;
	}

	void SpirvBuilder::EmitKill()
	{
		if (m_blockTerminated)
			return;
		PushOp(m_body, spv::OpKill, {});
		m_blockTerminated = true;
	}

	void SpirvBuilder::EmitReturn()
	{
		if (m_blockTerminated)
			return;
		PushOp(m_body, spv::OpReturn, {});
		m_blockTerminated = true;
	}

	std::vector<uint32_t> SpirvBuilder::Finish()
	{
		SpvId voidType = TypeVoid();
		SpvId funcType = AllocId();
		PushOp(m_typesConstsGlobals, spv::OpTypeFunction, { funcType, voidType });

		std::vector<uint32_t> out;
		out.reserve(64 + m_decorations.size() + m_typesConstsGlobals.size() + m_localVars.size() + m_body.size());

		// 1. Header (SPIR-V 1.3)
		out.push_back(spv::MagicNumber);
		out.push_back(0x00010300u); // SPIR-V 1.3
		out.push_back(0u);          // Generator magic
		out.push_back(m_nextId);    // Bound
		out.push_back(0u);          // Schema

		// 2. Capabilities
		for (auto cap : m_capabilities)
			PushOp(out, spv::OpCapability, { static_cast<uint32_t>(cap) });

		// 3. Extensions
		for (const auto& ext : m_extensions)
		{
			std::vector<uint32_t> words;
			PushString(words, ext);
			PushOpVec(out, spv::OpExtension, words);
		}

		// 4. ExtInstImport "GLSL.std.450"
		{
			std::vector<uint32_t> words;
			words.push_back(m_glslStd450Id);
			PushString(words, "GLSL.std.450");
			PushOpVec(out, spv::OpExtInstImport, words);
		}

		// 5. MemoryModel
		PushOp(out, spv::OpMemoryModel, { static_cast<uint32_t>(spv::AddressingModelLogical), static_cast<uint32_t>(spv::MemoryModelGLSL450) });

		// 6. EntryPoint
		{
			std::vector<uint32_t> words;
			words.push_back(static_cast<uint32_t>(m_execModel));
			words.push_back(m_mainFuncId);
			PushString(words, "main");
			words.insert(words.end(), m_interfaceVars.begin(), m_interfaceVars.end());
			PushOpVec(out, spv::OpEntryPoint, words);
		}

		// 7. ExecutionMode
		out.insert(out.end(), m_execModes.begin(), m_execModes.end());

		// 8. Decorations
		out.insert(out.end(), m_decorations.begin(), m_decorations.end());

		// 9. Types, Constants, Global Variables
		out.insert(out.end(), m_typesConstsGlobals.begin(), m_typesConstsGlobals.end());

		// 10. Main function definition
		PushOp(out, spv::OpFunction, { voidType, m_mainFuncId, static_cast<uint32_t>(spv::FunctionControlMaskNone), funcType });
		PushOp(out, spv::OpLabel, { m_mainEntryLabel });
		out.insert(out.end(), m_localVars.begin(), m_localVars.end());
		out.insert(out.end(), m_body.begin(), m_body.end());
		PushOp(out, spv::OpFunctionEnd, {});

		return out;
	}
}
