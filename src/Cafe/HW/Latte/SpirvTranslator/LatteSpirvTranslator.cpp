#include "Cafe/HW/Latte/SpirvTranslator/LatteSpirvTranslator.h"
#include "Cafe/HW/Latte/SpirvTranslator/ScalarSsaIR.h"
#include "Cafe/HW/Latte/SpirvTranslator/SpirvBuilder.h"

#include "Cafe/HW/Latte/Core/LatteConst.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteDraw.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LatteShaderAssembly.h"
#include "Cafe/HW/Latte/ISA/RegDefines.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerInternal.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerInstructions.h"
#include "config/ActiveSettings.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace LatteSpirv
{
	namespace
	{
		enum class UfMemberKind : uint8_t
		{
			Remapped = 0,
			UniformRegister,
			WindowSpaceTransform,
			ZTransform,
			AttrDecodeFlags,
			AlphaTestRef,
			AlphaTestFunc,
			PointSize,
			FragCoordScale,
			VerticesPerInstance,
			StreamoutBase0,
			StreamoutBase1,
			StreamoutBase2,
			StreamoutBase3,
			StreamoutEnable,
			Count
		};

		struct UfMemberLayout
		{
			int32_t memberIndex{ -1 };
			uint32_t byteOffset{ 0 };
			uint32_t arrayCount{ 0 };
			ValType scalarType{ ValType::F32 };
			uint8_t vecWidth{ 1 };
		};

		struct VaryingSlot
		{
			uint32_t semanticId{ 0 };
			uint32_t location{ 0 };
			bool isFlat{ false };
			bool isNoPerspective{ false };
		};

		struct Translator
		{
			LatteDecompilerShaderContext* ctx{ nullptr };
			LatteDecompilerShader* shader{ nullptr };
			ScalarSsaModule ir;
			const char* rejectReason{ nullptr };

			bool isVS{ false };
			bool isPS{ false };
			bool strictMul{ true };
			bool hasControlFlow{ false };
			bool depth0AlwaysActive{ true };
			bool writesDepth{ false };
			bool usesVertexId{ false };
			bool usesInstanceId{ false };
			bool usesPointCoord{ false };
			bool usesFrontFacing{ false };
			bool activeMaskAlwaysTrueAtTop{ true };
			int cfNestingDepth{ 0 };

			// Uniform block layout
			std::array<UfMemberLayout, static_cast<size_t>(UfMemberKind::Count)> ufMembers{};
			uint32_t ufBlockMemberCount{ 0 };
			uint32_t ufBlockByteSize{ 0 };
			std::array<uint32_t, LATTE_NUM_MAX_UNIFORM_BUFFERS> cbankSizes{};

			// Varyings & attributes
			std::vector<VaryingSlot> vsOutputs; // indexed by vsVaryingSlotIdx
			std::array<int32_t, 256> vsSemToSlot{};
			std::vector<VaryingSlot> psInputs;  // indexed by psVaryingSlotIdx
			std::array<int32_t, 256> psSemToSlot{};

			// Register state: pure SSA when !needsVar, cached LocalVar when needsVar
			std::array<std::array<bool, 4>, 128> gprNeedsVar{};
			std::array<std::array<bool, 4>, 128> gprWrittenInGuarded{};
			std::array<std::array<uint32_t, 4>, 128> gprVarId{};
			std::array<std::array<SsaId, 4>, 128> gprSsa{};

			std::array<bool, 4> arNeedsVar{};
			std::array<bool, 4> arWrittenInGuarded{};
			std::array<uint32_t, 4> arVarId{};
			std::array<SsaId, 4> arSsa{};

			// Static uniform/cbank load CSE caches (top-level dominates all; local cleared per block)
			std::unordered_map<uint64_t, SsaId> topUfCache;
			std::unordered_map<uint64_t, SsaId> localUfCache;
			std::unordered_map<uint64_t, SsaId> topCbankCache;
			std::unordered_map<uint64_t, SsaId> localCbankCache;

			// Active mask stack local vars (when modifiesPixelActiveState)
			std::vector<uint32_t> activeStackVar;
			std::vector<uint32_t> activeStackCVar;
			uint32_t aluBreakVar{ 0xFFFFFFFFu };
			std::vector<uint32_t> loopActiveVars;
			std::vector<uint32_t> loopCounterVars;

			// Cubemap array index vars (if SET_CUBEMAP_INDEX used)
			std::array<uint32_t, LATTE_NUM_MAX_TEX_UNITS> cubeArrayIdxVar{};
			std::array<SsaId, LATTE_NUM_MAX_TEX_UNITS> cubeArrayIdxSsa{};

			// Streamout base offsets (computed in main entry)
			std::array<SsaId, LATTE_NUM_STREAMOUT_BUFFER> sbBaseSsa{};

			// Intra-group ALU state
			std::array<SsaId, 4> prevPV{};
			SsaId prevPS{ kInvalidSsa };
			std::array<SsaId, 4> curPV{};
			SsaId curPS{ kInvalidSsa };
			struct PendingWrite
			{
				uint8_t gpr;
				uint8_t chan;
				SsaId val;
			};
			std::vector<PendingWrite> pendingWrites;
			std::array<std::array<SsaId, 4>, 128> groupSnapshot{};
			std::array<std::array<bool, 4>, 128> groupSnapshotValid{};

			bool Reject(const char* reason)
			{
				rejectReason = reason;
				return false;
			}

			bool CheckEligibility()
			{
				if (!ctx->options || !ctx->options->stateIndependentMode)
					return Reject("not_stateless");
				if (ctx->options->usesGeometryShader)
					return Reject("geometry_shader");
				if (ctx->shaderType != LatteConst::ShaderType::Vertex && ctx->shaderType != LatteConst::ShaderType::Pixel)
					return Reject("unsupported_stage");
				if (!ctx->list_subroutines.empty())
					return Reject("subroutines");
				if (ctx->analyzer.usesRelativeGPRRead || ctx->analyzer.usesRelativeGPRWrite)
					return Reject("relative_gpr");
				if (ctx->analyzer.hasGradientLookup)
					return Reject("gradient_lookup");
				if (ctx->analyzer.hasSSBORead || ctx->analyzer.hasSSBOWrite)
					return Reject("ssbo_rw");
				if (ctx->analyzer.texUnitUsesTexelCoordinates.any())
					return Reject("texel_coords");
				if (ctx->analyzer.hasStreamoutEnable && !ctx->options->useTFViaSSBO)
					return Reject("xfb_non_ssbo");

				for (int i = 0; i < LATTE_NUM_MAX_TEX_UNITS; i++)
				{
					if (!ctx->output->textureUnitMask[i])
						continue;
					if (shader->textureUsesDepthCompare[i])
						return Reject("shadow_tex");
					if (shader->textureIsIntegerFormat[i])
						return Reject("int_tex");
					auto dim = shader->textureUnitDim[i];
					if (dim != Latte::E_DIM::DIM_1D && dim != Latte::E_DIM::DIM_2D &&
						dim != Latte::E_DIM::DIM_2D_MSAA && dim != Latte::E_DIM::DIM_2D_ARRAY &&
						dim != Latte::E_DIM::DIM_3D && dim != Latte::E_DIM::DIM_CUBEMAP)
						return Reject("unsupported_tex_dim");
				}
				return true;
			}

			bool BuildResourceLayouts()
			{
				isVS = (ctx->shaderType == LatteConst::ShaderType::Vertex);
				isPS = (ctx->shaderType == LatteConst::ShaderType::Pixel);
				strictMul = ctx->options->strictMul;
				vsSemToSlot.fill(-1);
				psSemToSlot.fill(-1);
				cubeArrayIdxVar.fill(0xFFFFFFFFu);
				cubeArrayIdxSsa.fill(kInvalidSsa);
				sbBaseSsa.fill(kInvalidSsa);

				// 1. Uniform block layout (100% matching LatteDecompilerEmitGLSLHeader::_emitUniformVariables for Vulkan)
				auto& uo = ctx->output->uniformOffsetsVK;
				uint32_t cur = 0;
				uint32_t memIdx = 0;
				auto addMember = [&](UfMemberKind kind, uint32_t align, uint32_t sizeBytes, ValType st, uint8_t vw, uint32_t arrCnt) -> uint32_t {
					cur = (cur + align - 1u) & ~(align - 1u);
					uint32_t off = cur;
					auto& m = ufMembers[static_cast<size_t>(kind)];
					m.memberIndex = static_cast<int32_t>(memIdx++);
					m.byteOffset = off;
					m.arrayCount = arrCnt;
					m.scalarType = st;
					m.vecWidth = vw;
					cur += sizeBytes;
					return off;
				};

				if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_REMAPPED)
				{
					uint32_t cnt = static_cast<uint32_t>(shader->list_remappedUniformEntries.size());
					uo.offset_remapped = addMember(UfMemberKind::Remapped, 16, 16 * cnt, ValType::I32, 4, cnt);
				}
				else if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CFILE)
				{
					uint32_t cnt = ctx->analyzer.uniformRegisterAccessTracker.DetermineSize(ctx->shaderBaseHash, 256);
					uo.offset_uniformRegister = addMember(UfMemberKind::UniformRegister, 16, 16 * cnt, ValType::I32, 4, cnt);
					uo.count_uniformRegister = cnt;
				}
				else if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
				{
					for (uint32_t i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
					{
						if (ctx->analyzer.uniformBufferAccessTracker[i].HasAccess())
							cbankSizes[i] = ctx->analyzer.uniformBufferAccessTracker[i].DetermineSize(ctx->shaderBaseHash, LATTE_GLSL_DYNAMIC_UNIFORM_BLOCK_SIZE);
					}
				}

				if (isVS)
				{
					uo.offset_windowSpaceToClipSpaceTransform = addMember(UfMemberKind::WindowSpaceTransform, 16, 16, ValType::F32, 4, 0);
					uo.offset_zTransform = addMember(UfMemberKind::ZTransform, 8, 8, ValType::F32, 2, 0);
					if (shader->statelessAttrCount > 0)
					{
						uint32_t numVec4 = (shader->statelessAttrCount + 3u) / 4u;
						uo.offset_attrDecodeFlags = addMember(UfMemberKind::AttrDecodeFlags, 16, 16 * numVec4, ValType::U32, 4, numVec4);
					}
				}
				if (isPS && ctx->options->statelessDynamicAlphaTest)
				{
					uo.offset_alphaTestRef = addMember(UfMemberKind::AlphaTestRef, 4, 4, ValType::F32, 1, 0);
					uo.offset_alphaTestFunc = addMember(UfMemberKind::AlphaTestFunc, 4, 4, ValType::U32, 1, 0);
				}
				if (ctx->analyzer.outputPointSize && !ctx->analyzer.writesPointSize && isVS)
				{
					uo.offset_pointSize = addMember(UfMemberKind::PointSize, 4, 4, ValType::F32, 1, 0);
				}
				if (isPS && ctx->analyzer.hasFragCoordAccess)
				{
					uo.offset_fragCoordScale = addMember(UfMemberKind::FragCoordScale, 16, 16, ValType::F32, 4, 0);
				}
				if (ctx->analyzer.useSSBOForStreamout && isVS)
				{
					uo.offset_verticesPerInstance = addMember(UfMemberKind::VerticesPerInstance, 4, 4, ValType::I32, 1, 0);
					for (uint32_t i = 0; i < LATTE_NUM_STREAMOUT_BUFFER; i++)
					{
						if (ctx->output->streamoutBufferWriteMask[i])
						{
							auto k = static_cast<UfMemberKind>(static_cast<uint8_t>(UfMemberKind::StreamoutBase0) + i);
							uo.offset_streamoutBufferBase[i] = addMember(k, 4, 4, ValType::I32, 1, 0);
						}
					}
					uo.offset_streamoutEnable = addMember(UfMemberKind::StreamoutEnable, 4, 4, ValType::U32, 1, 0);
				}
				uo.offset_endOfBlock = cur;
				ctx->output->uniformOffsetsGL = uo;
				ufBlockMemberCount = memIdx;
				ufBlockByteSize = cur;
				if (ufBlockMemberCount > 0 && (!ctx->hasUniformVarBlock || ctx->output->resourceMappingVK.uniformVarsBufferBindingPoint < 0))
					return Reject("missing_ufblock_binding");
				if (isVS)
				{
					for (uint32_t k = 0; k < shader->statelessAttrCount; k++)
					{
						uint32_t semId = shader->statelessAttrSemantics[k];
						if (ctx->output->resourceMappingVK.attributeMapping[semId] < 0)
							return Reject("bad_attr_loc");
					}
				}

				// 2. VS outputs or PS inputs (matching _emitVSExports / _emitPSImports)
				if (isVS)
				{
					uint32_t paramMask = shader->outputParameterMask;
					std::bitset<256> emitted;
					for (uint32_t i = 0; i < 32; i++)
					{
						if ((paramMask & (1u << i)) == 0)
							continue;
						uint32_t semId = (ctx->contextRegisters[mmSPI_VS_OUT_ID_0 + (i / 4)] >> (8 * (i % 4))) & 0xFF;
						if (semId > LATTE_ANALYZER_IMPORT_INDEX_PARAM_MAX || emitted.test(semId))
							continue;
						emitted.set(semId);
						sint8 loc = ctx->options->semanticLocationMap ? ctx->options->semanticLocationMap->GetOrAssign(static_cast<uint8>(semId)) : -1;
						if (loc < 0)
							return Reject("varying_overflow");
						shader->statelessVsExportSemanticMask[semId >> 5] |= (1u << (semId & 31));
						vsSemToSlot[semId] = static_cast<int32_t>(vsOutputs.size());
						vsOutputs.push_back({ semId, static_cast<uint32_t>(loc), false, false });
					}
				}
				else if (isPS)
				{
					LatteShaderPSInputTable* psTable = ctx->analyzer.useLocalPsInputTable ? &ctx->analyzer.localPsInputTable : LatteSHRC_GetPSInputTable();
					std::bitset<256> emitted;
					for (sint32 i = 0; i < psTable->count; i++)
					{
						uint32_t semId = psTable->import[i].semanticId;
						if (semId > LATTE_ANALYZER_IMPORT_INDEX_PARAM_MAX)
							continue;
						if ((ctx->options->statelessPsMissingInputMask & (1u << i)) != 0)
							continue;
						if ((ctx->analyzer.gprUseMask[i / 8] & (1 << (i % 8))) == 0)
							continue;
						if (emitted.test(semId))
							continue;
						emitted.set(semId);
						sint8 loc = ctx->options->semanticLocationMap ? ctx->options->semanticLocationMap->GetOrAssign(static_cast<uint8>(semId)) : -1;
						if (loc < 0)
							return Reject("varying_overflow");
						psSemToSlot[semId] = static_cast<int32_t>(psInputs.size());
						psInputs.push_back({ semId, static_cast<uint32_t>(loc), psTable->import[i].isFlat, psTable->import[i].isNoPerspective });
					}
				}
				return true;
			}

			bool NeedsCfGuard(const LatteDecompilerCFInstruction& cf, bool alwaysTrueAtTop) const
			{
				if (!ctx->analyzer.modifiesPixelActiveState || alwaysTrueAtTop)
					return false;
				int cIdx = (cf.type == GPU7_CF_INST_ALU_PUSH_BEFORE) ? cf.activeStackDepth : (cf.activeStackDepth + 1);
				if (depth0AlwaysActive && cIdx == 1)
					return false;
				return true;
			}

			void AnalyzeControlFlowVars()
			{
				hasControlFlow = ctx->analyzer.modifiesPixelActiveState || ctx->analyzer.hasLoops;
				depth0AlwaysActive = true;
				for (auto& row : gprNeedsVar) row.fill(false);
				for (auto& row : gprWrittenInGuarded) row.fill(false);
				for (auto& row : gprVarId) row.fill(0xFFFFFFFFu);
				for (auto& row : gprSsa) row.fill(kInvalidSsa);
				arNeedsVar.fill(false);
				arWrittenInGuarded.fill(false);
				arVarId.fill(0xFFFFFFFFu);
				arSsa.fill(kInvalidSsa);

				if (!hasControlFlow)
					return;

				// Pass 1: Determine if activeStackVar[0]/activeStackCVar[1] can ever become false.
				// In standard structured shaders, all PUSH_BEFORE/ELSE occur at activeStackDepth >= 1,
				// so depth 0 (activeStackCVar[1]) is provably always true.
				for (const auto& cf : ctx->cfInstructions)
				{
					if ((cf.type == GPU7_CF_INST_ALU_PUSH_BEFORE || cf.type == GPU7_CF_INST_ELSE || cf.type == GPU7_CF_INST_ALU_ELSE_AFTER) &&
						cf.activeStackDepth <= 0)
					{
						depth0AlwaysActive = false;
						break;
					}
					if ((cf.type == GPU7_CF_INST_ALU_POP_AFTER && cf.activeStackDepth < 1) ||
						(cf.type == GPU7_CF_INST_ALU_POP2_AFTER && cf.activeStackDepth < 2) ||
						(cf.type == GPU7_CF_INST_POP && cf.activeStackDepth < static_cast<int>(cf.popCount)))
					{
						depth0AlwaysActive = false;
						break;
					}
				}

				// Pass 2: Exact liveness for Function LocalVar promotion.
				// A register (r, c) only needs a LocalVar when:
				//   (1) it is written inside a guarded CF clause or loop (gprWrittenInGuarded), AND
				//   (2) it has at least one upward-exposed read across a CF clause boundary (hasExposedRead).
				// Registers written only at unconditional top-level stay pure SSA (dominating all later uses).
				// Registers written only as clause-local temps inside a branch stay pure SSA (cache cleared at block edges).
				std::array<std::array<bool, 4>, 128> hasExposedRead{};
				std::array<bool, 4> arExposedRead{};
				int loopDepth = 0;
				bool alwaysTrueAtTop = true;

				for (const auto& cf : ctx->cfInstructions)
				{
					if (cf.type == GPU7_CF_INST_LOOP_START_DX10 || cf.type == GPU7_CF_INST_LOOP_START_NO_AL)
					{
						alwaysTrueAtTop = false;
						loopDepth++;
						continue;
					}
					if (cf.type == GPU7_CF_INST_LOOP_END)
					{
						if (loopDepth > 0) loopDepth--;
						continue;
					}
					if (cf.type == GPU7_CF_INST_ELSE)
					{
						alwaysTrueAtTop = false;
						continue;
					}

					if (cf.type == GPU7_CF_INST_ALU || cf.type == GPU7_CF_INST_ALU_PUSH_BEFORE ||
						cf.type == GPU7_CF_INST_ALU_POP_AFTER || cf.type == GPU7_CF_INST_ALU_POP2_AFTER ||
						cf.type == GPU7_CF_INST_ALU_BREAK || cf.type == GPU7_CF_INST_ALU_ELSE_AFTER)
					{
						if (cf.type != GPU7_CF_INST_ALU)
							alwaysTrueAtTop = false;

						bool inGuardedOrLoop = (loopDepth > 0) || NeedsCfGuard(cf, alwaysTrueAtTop);
						std::array<std::array<bool, 4>, 128> clauseWritten{};
						std::array<bool, 4> clauseArWritten{};

						size_t n = cf.instructionsALU.size();
						size_t i = 0;
						while (i < n)
						{
							uint32_t grpIdx = cf.instructionsALU[i].instructionGroupIndex;
							size_t grpEnd = i;
							while (grpEnd < n && cf.instructionsALU[grpEnd].instructionGroupIndex == grpIdx)
								grpEnd++;

							// All reads in an ALU group execute before any writes in the same group
							for (size_t j = i; j < grpEnd; j++)
							{
								const auto& a = cf.instructionsALU[j];
								if (!a.isOP3 && a.opcode == ALU_OP2_INST_NOP)
									continue;
								int nOps = a.isOP3 ? 3 : 2;
								for (int k = 0; k < nOps; k++)
								{
									const auto& op = a.sourceOperand[k];
									if (GPU7_ALU_SRC_IS_GPR(op.sel))
									{
										uint32_t r = GPU7_ALU_SRC_GET_GPR_INDEX(op.sel);
										uint32_t c = op.chan & 3u;
										if (r < 128 && !clauseWritten[r][c])
											hasExposedRead[r][c] = true;
									}
									if (op.rel != 0 && a.indexMode <= GPU7_INDEX_AR_W)
									{
										if (!clauseArWritten[a.indexMode])
											arExposedRead[a.indexMode] = true;
									}
								}
							}

							for (size_t j = i; j < grpEnd; j++)
							{
								const auto& a = cf.instructionsALU[j];
								if (a.writeMask != 0 && a.destGpr < 128 && a.destElem < 4)
								{
									clauseWritten[a.destGpr][a.destElem] = true;
									if (inGuardedOrLoop)
										gprWrittenInGuarded[a.destGpr][a.destElem] = true;
								}
								if (!a.isOP3 && (a.opcode == ALU_OP2_INST_MOVA_FLOOR || a.opcode == ALU_OP2_INST_MOVA_INT) && a.destElem < 4)
								{
									clauseArWritten[a.destElem] = true;
									if (inGuardedOrLoop)
										arWrittenInGuarded[a.destElem] = true;
								}
							}

							i = grpEnd;
						}
					}
					else if (cf.type == GPU7_CF_INST_TEX)
					{
						bool inGuardedOrLoop = (loopDepth > 0) || NeedsCfGuard(cf, alwaysTrueAtTop);
						std::array<std::array<bool, 4>, 128> clauseWritten{};

						for (const auto& t : cf.instructionsTEX)
						{
							if (t.srcGpr >= 0 && t.srcGpr < 128)
							{
								uint32_t sr = static_cast<uint32_t>(t.srcGpr);
								if (t.opcode == GPU7_TEX_INST_VFETCH || t.opcode == GPU7_TEX_INST_SET_CUBEMAP_INDEX)
								{
									uint32_t c = static_cast<uint32_t>(t.textureFetch.srcSel[0] & 3);
									if (!clauseWritten[sr][c])
										hasExposedRead[sr][c] = true;
								}
								else if (t.opcode == GPU7_TEX_INST_GET_TEXTURE_RESINFO)
								{
									sint8 sel = t.textureFetch.srcSel[3];
									if (sel >= 0 && sel < 4 && !clauseWritten[sr][sel])
										hasExposedRead[sr][sel] = true;
								}
								else
								{
									for (int k = 0; k < 4; k++)
									{
										sint8 sel = t.textureFetch.srcSel[k];
										if (sel >= 0 && sel < 4 && !clauseWritten[sr][sel])
											hasExposedRead[sr][sel] = true;
									}
								}
							}

							if (t.opcode != GPU7_TEX_INST_SET_CUBEMAP_INDEX && t.dstGpr >= 0 && t.dstGpr < 128)
							{
								uint32_t dr = static_cast<uint32_t>(t.dstGpr);
								for (int c = 0; c < 4; c++)
								{
									bool writesChan = (t.opcode == GPU7_TEX_INST_VFETCH)
										? (t.dstSel[c] >= 0 && t.dstSel[c] < 4)
										: (t.dstSel[c] != 7);
									if (writesChan)
									{
										clauseWritten[dr][c] = true;
										if (inGuardedOrLoop)
											gprWrittenInGuarded[dr][c] = true;
									}
								}
							}
						}
					}
					else if (cf.type == GPU7_CF_INST_EXPORT || cf.type == GPU7_CF_INST_EXPORT_DONE)
					{
						uint32_t burstCount = cf.exportBurstCount + 1;
						for (uint32_t b = 0; b < burstCount; b++)
						{
							uint32_t r = cf.exportSourceGPR + b;
							if (r >= 128) break;
							for (uint32_t c = 0; c < 4; c++)
							{
								uint8_t sel = cf.exportComponentSel[c];
								if (sel < 4)
									hasExposedRead[r][sel] = true;
							}
						}
					}
					else if (cf.type == GPU7_CF_INST_MEM_STREAM0_WRITE || cf.type == GPU7_CF_INST_MEM_STREAM1_WRITE)
					{
						uint32_t r = cf.exportSourceGPR;
						uint32_t arrSize = std::min<uint32_t>(cf.memWriteArraySize + 1, 4u);
						if (r < 128)
						{
							for (uint32_t c = 0; c < arrSize; c++)
							{
								if ((cf.memWriteCompMask & (1u << c)) != 0)
									hasExposedRead[r][c] = true;
							}
						}
					}
				}

				for (uint32_t r = 0; r < 128; r++)
				{
					for (uint32_t c = 0; c < 4; c++)
					{
						if (gprWrittenInGuarded[r][c] && hasExposedRead[r][c])
						{
							gprNeedsVar[r][c] = true;
							gprVarId[r][c] = ir.AllocLocalVar(ValType::F32, 0u);
						}
					}
				}
				for (uint32_t c = 0; c < 4; c++)
				{
					if (arWrittenInGuarded[c] && arExposedRead[c])
					{
						arNeedsVar[c] = true;
						arVarId[c] = ir.AllocLocalVar(ValType::I32, 0u);
					}
				}

				// Active mask stack local vars
				if (ctx->analyzer.modifiesPixelActiveState)
				{
					int depth = std::max(0, ctx->analyzer.activeStackMaxDepth);
					activeStackVar.resize(depth + 1);
					activeStackCVar.resize(depth + 2);
					for (int i = 0; i <= depth; i++)
						activeStackVar[i] = ir.AllocLocalVar(ValType::Bool, i == 0 ? 1u : 0u);
					for (int i = 0; i <= depth + 1; i++)
						activeStackCVar[i] = ir.AllocLocalVar(ValType::Bool, (i == 0 || i == 1) ? 1u : 0u);
				}
			}

			void InvalidateBlockCache()
			{
				for (uint32_t r = 0; r < 128; r++)
				{
					for (uint32_t c = 0; c < 4; c++)
					{
						if (gprNeedsVar[r][c] || gprWrittenInGuarded[r][c])
							gprSsa[r][c] = kInvalidSsa;
					}
				}
				for (uint32_t c = 0; c < 4; c++)
				{
					if (arNeedsVar[c] || arWrittenInGuarded[c])
						arSsa[c] = kInvalidSsa;
				}
				localUfCache.clear();
				localCbankCache.clear();
			}

			void EmitIf(SsaId cond)
			{
				IrInst ifI{}; ifI.op = IrOp::If; ifI.numArgs = 1; ifI.args[0] = cond;
				ir.EmitRaw(ifI);
				cfNestingDepth++;
				InvalidateBlockCache();
			}

			void EmitElse()
			{
				IrInst el{}; el.op = IrOp::Else;
				ir.EmitRaw(el);
				InvalidateBlockCache();
			}

			void EmitEndIf()
			{
				IrInst ei{}; ei.op = IrOp::EndIf;
				ir.EmitRaw(ei);
				cfNestingDepth--;
				InvalidateBlockCache();
			}

			void EmitLoopBegin()
			{
				IrInst lb{}; lb.op = IrOp::LoopBegin;
				ir.EmitRaw(lb);
				cfNestingDepth++;
				InvalidateBlockCache();
			}

			void EmitLoopEnd()
			{
				IrInst le{}; le.op = IrOp::LoopEnd;
				ir.EmitRaw(le);
				cfNestingDepth--;
				InvalidateBlockCache();
			}

			SsaId ReadGpr(uint32_t r, uint32_t c)
			{
				if (gprSsa[r][c] != kInvalidSsa)
					return gprSsa[r][c];
				if (gprNeedsVar[r][c])
				{
					SsaId v = ir.EmitVarLoad(gprVarId[r][c]);
					gprSsa[r][c] = v;
					return v;
				}
				SsaId z = ir.ConstF32(0.0f);
				gprSsa[r][c] = z;
				return z;
			}

			void WriteGpr(uint32_t r, uint32_t c, SsaId val)
			{
				if (gprNeedsVar[r][c])
				{
					SsaId fval = ir.AsF32(val);
					ir.EmitVarStore(gprVarId[r][c], fval);
					gprSsa[r][c] = fval;
				}
				else
				{
					gprSsa[r][c] = val;
				}
			}

			SsaId ReadAr(uint32_t c)
			{
				if (arSsa[c] != kInvalidSsa)
					return arSsa[c];
				if (arNeedsVar[c])
				{
					SsaId v = ir.EmitVarLoad(arVarId[c]);
					arSsa[c] = v;
					return v;
				}
				SsaId z = ir.ConstI32(0);
				arSsa[c] = z;
				return z;
			}

			void WriteAr(uint32_t c, SsaId val)
			{
				SsaId iv = ir.AsI32(val);
				if (arNeedsVar[c])
					ir.EmitVarStore(arVarId[c], iv);
				arSsa[c] = iv;
			}

			SsaId LoadUfScalar(UfMemberKind kind, uint32_t arrayIdxOrChan, uint32_t chan = 0, SsaId dynIdx = kInvalidSsa)
			{
				uint64_t cacheKey = 0;
				if (dynIdx == kInvalidSsa)
				{
					cacheKey = (static_cast<uint64_t>(kind) << 40) | (static_cast<uint64_t>(arrayIdxOrChan) << 8) | static_cast<uint64_t>(chan);
					if (auto it = topUfCache.find(cacheKey); it != topUfCache.end())
						return it->second;
					if (cfNestingDepth > 0)
					{
						if (auto it = localUfCache.find(cacheKey); it != localUfCache.end())
							return it->second;
					}
				}
				const auto& m = ufMembers[static_cast<size_t>(kind)];
				IrInst inst{};
				inst.op = IrOp::LoadUniformBlockScalar;
				inst.type = m.scalarType;
				inst.imm0 = static_cast<uint32_t>(m.memberIndex);
				inst.imm1 = arrayIdxOrChan;
				inst.imm2 = chan;
				if (dynIdx != kInvalidSsa)
				{
					inst.numArgs = 1;
					inst.args[0] = dynIdx;
				}
				SsaId res = ir.EmitRaw(inst);
				if (dynIdx == kInvalidSsa)
				{
					if (cfNestingDepth == 0)
						topUfCache.emplace(cacheKey, res);
					else
						localUfCache.emplace(cacheKey, res);
				}
				return res;
			}

			SsaId LoadCbankScalar(uint32_t bankIdx, uint32_t staticOff, uint32_t chan, SsaId dynIdx = kInvalidSsa)
			{
				uint64_t cacheKey = 0;
				if (dynIdx == kInvalidSsa)
				{
					cacheKey = (static_cast<uint64_t>(bankIdx) << 40) | (static_cast<uint64_t>(staticOff) << 8) | static_cast<uint64_t>(chan);
					if (auto it = topCbankCache.find(cacheKey); it != topCbankCache.end())
						return it->second;
					if (cfNestingDepth > 0)
					{
						if (auto it = localCbankCache.find(cacheKey); it != localCbankCache.end())
							return it->second;
					}
				}
				IrInst inst{};
				inst.op = IrOp::LoadCbankScalar;
				inst.type = ValType::F32;
				inst.imm0 = bankIdx;
				inst.imm1 = staticOff;
				inst.imm2 = chan;
				if (dynIdx != kInvalidSsa)
				{
					inst.numArgs = 1;
					inst.args[0] = dynIdx;
				}
				SsaId res = ir.EmitRaw(inst);
				if (dynIdx == kInvalidSsa)
				{
					if (cfNestingDepth == 0)
						topCbankCache.emplace(cacheKey, res);
					else
						localCbankCache.emplace(cacheKey, res);
				}
				return res;
			}

			// Stateless vertex attribute decode is emitted once in vectorized SPIR-V (single non-unrolled
			// loop for N>=2) at the top of main(), so ScalarSsaIR only references decoded channels.
			void EmitStatelessAttrDecode(uint32_t attrSlotIdx, uint32_t regIdx)
			{
				for (uint32_t c = 0; c < 4; c++)
				{
					IrInst li{};
					li.op = IrOp::LoadVertexAttr;
					li.type = ValType::U32;
					li.imm0 = attrSlotIdx;
					li.imm1 = c;
					WriteGpr(regIdx, c, ir.AsF32(ir.EmitRaw(li)));
				}
			}

			void EmitShaderPreamble()
			{
				if (isVS)
				{
					// Streamout base offset calculation
					if (ctx->analyzer.useSSBOForStreamout && ctx->analyzer.hasStreamoutWrite)
					{
						usesVertexId = true;
						usesInstanceId = true;
						IrInst lv{}; lv.op = IrOp::LoadBuiltinVertexId; lv.type = ValType::I32;
						SsaId vtxId = ir.EmitRaw(lv);
						IrInst li{}; li.op = IrOp::LoadBuiltinInstanceId; li.type = ValType::I32;
						SsaId instId = ir.EmitRaw(li);
						SsaId vpi = LoadUfScalar(UfMemberKind::VerticesPerInstance, 0);
						SsaId vtxGlobal = ir.EmitBinary(IrOp::IAdd, ValType::I32, vtxId,
							ir.EmitBinary(IrOp::IMul, ValType::I32, vpi, instId));
						for (uint32_t i = 0; i < LATTE_NUM_STREAMOUT_BUFFER; i++)
						{
							if (!ctx->output->streamoutBufferWriteMask[i])
								continue;
							auto k = static_cast<UfMemberKind>(static_cast<uint8_t>(UfMemberKind::StreamoutBase0) + i);
							SsaId baseBytes = LoadUfScalar(k, 0);
							SsaId baseWords = ir.EmitBinary(IrOp::AShr, ValType::I32, baseBytes, ir.ConstI32(2));
							int32_t strideWords = static_cast<int32_t>(ctx->output->streamoutBufferStride[i] / 4u);
							SsaId off = ir.EmitBinary(IrOp::IMul, ValType::I32, vtxGlobal, ir.ConstI32(strideWords));
							sbBaseSsa[i] = ir.EmitBinary(IrOp::IAdd, ValType::I32, baseWords, off);
						}
					}

					// R0 = ivec4(gl_VertexID, 0, 0, gl_InstanceID)
					if ((ctx->analyzer.gprUseMask[0] & 1) != 0)
					{
						usesVertexId = true;
						usesInstanceId = true;
						IrInst lv{}; lv.op = IrOp::LoadBuiltinVertexId; lv.type = ValType::I32;
						SsaId vtxId = ir.EmitRaw(lv);
						IrInst li{}; li.op = IrOp::LoadBuiltinInstanceId; li.type = ValType::I32;
						SsaId instId = ir.EmitRaw(li);
						WriteGpr(0, 0, ir.AsF32(vtxId));
						WriteGpr(0, 1, ir.ConstF32(0.0f));
						WriteGpr(0, 2, ir.ConstF32(0.0f));
						WriteGpr(0, 3, ir.AsF32(instId));
					}

					// Stateless vertex attributes
					for (uint32_t k = 0; k < shader->statelessAttrCount; k++)
					{
						uint32_t regIdx = ctx->analyzer.statelessAttrRegIndex[k];
						EmitStatelessAttrDecode(k, regIdx);
					}
				}
				else if (isPS)
				{
					LatteShaderPSInputTable* psTable = ctx->analyzer.useLocalPsInputTable ? &ctx->analyzer.localPsInputTable : LatteSHRC_GetPSInputTable();
					uint32_t psControl1 = ctx->contextRegisters[mmSPI_PS_IN_CONTROL_1];
					uint8_t frontFace_enabled = (psControl1 >> 8) & 1;
					uint8_t frontFace_chan = (psControl1 >> 9) & 3;
					uint8_t frontFace_regIndex = (psControl1 >> 12) & 0x1F;

					if (psTable->paramGen != 0)
					{
						usesPointCoord = true;
						uint32_t r = psTable->paramGenGPR;
						IrInst px{}; px.op = IrOp::LoadBuiltinPointCoord; px.type = ValType::F32; px.imm0 = 0;
						IrInst py{}; py.op = IrOp::LoadBuiltinPointCoord; py.type = ValType::F32; py.imm0 = 1;
						SsaId pcx = ir.EmitRaw(px);
						SsaId pcy = ir.EmitRaw(py);
						WriteGpr(r, 0, pcx);
						WriteGpr(r, 1, pcy);
						WriteGpr(r, 2, pcx);
						WriteGpr(r, 3, pcy);
					}

					for (sint32 i = 0; i < psTable->count; i++)
					{
						if ((ctx->analyzer.gprUseMask[i / 8] & (1 << (i % 8))) == 0)
							continue;
						uint32_t semId = psTable->import[i].semanticId;
						if (semId == LATTE_ANALYZER_IMPORT_INDEX_SPIPOSITION)
						{
							// GET_FRAGCOORD() = vec4(gl_FragCoord.xy * uf_fragCoordScale.xy, gl_FragCoord.z, 1.0 / gl_FragCoord.w)
							SsaId fc[4];
							for (uint32_t c = 0; c < 4; c++)
							{
								IrInst lf{}; lf.op = IrOp::LoadBuiltinFragCoord; lf.type = ValType::F32; lf.imm0 = c;
								fc[c] = ir.EmitRaw(lf);
							}
							SsaId sx = LoadUfScalar(UfMemberKind::FragCoordScale, 0);
							SsaId sy = LoadUfScalar(UfMemberKind::FragCoordScale, 1);
							WriteGpr(i, 0, ir.EmitBinary(IrOp::FMul, ValType::F32, fc[0], sx));
							WriteGpr(i, 1, ir.EmitBinary(IrOp::FMul, ValType::F32, fc[1], sy));
							WriteGpr(i, 2, fc[2]);
							WriteGpr(i, 3, ir.EmitBinary(IrOp::FDiv, ValType::F32, ir.ConstF32(1.0f), fc[3]));
							continue;
						}

						if ((ctx->options->statelessPsMissingInputMask & (1u << i)) != 0)
						{
							uint8_t def = psTable->import[i].defaultValue & 3;
							static constexpr float kDef[4][4] = {
								{ 0.0f, 0.0f, 0.0f, 0.0f },
								{ 0.0f, 0.0f, 0.0f, 1.0f },
								{ 1.0f, 1.0f, 1.0f, 0.0f },
								{ 1.0f, 1.0f, 1.0f, 1.0f },
							};
							for (uint32_t c = 0; c < 4; c++)
								WriteGpr(i, c, ir.ConstF32(kDef[def][c]));
						}
						else if (semId <= LATTE_ANALYZER_IMPORT_INDEX_PARAM_MAX && psSemToSlot[semId] >= 0)
						{
							uint32_t slot = static_cast<uint32_t>(psSemToSlot[semId]);
							for (uint32_t c = 0; c < 4; c++)
							{
								IrInst lp{}; lp.op = IrOp::LoadPsVarying; lp.type = ValType::F32; lp.imm0 = slot; lp.imm1 = c;
								WriteGpr(i, c, ir.EmitRaw(lp));
							}
						}
					}

					if (frontFace_enabled && (ctx->analyzer.gprUseMask[0] & 1) != 0)
					{
						usesFrontFacing = true;
						IrInst lf{}; lf.op = IrOp::LoadBuiltinFrontFacing; lf.type = ValType::Bool;
						SsaId ff = ir.EmitRaw(lf);
						WriteGpr(frontFace_regIndex, frontFace_chan, ir.EmitSelect(ff, ir.ConstF32(1.0f), ir.ConstF32(0.0f)));
					}
				}
			}

			SsaId ReadGroupGpr(uint32_t r, uint32_t c)
			{
				if (groupSnapshotValid[r][c])
					return groupSnapshot[r][c];
				SsaId v = ReadGpr(r, c);
				groupSnapshot[r][c] = v;
				groupSnapshotValid[r][c] = true;
				return v;
			}

			SsaId ReadAluSource(const LatteDecompilerALUInstruction& inst, int opIdx, ValType reqType, bool& outIsConstOrLit)
			{
				outIsConstOrLit = false;
				const auto& op = inst.sourceOperand[opIdx];
				const uint32_t sel = op.sel;
				const uint32_t chan = op.chan & 3u;
				const bool hasFloatMod = (op.abs != 0 || op.neg != 0);
				const ValType fetchType = hasFloatMod ? ValType::F32 : reqType;

				SsaId val = kInvalidSsa;
				if (GPU7_ALU_SRC_IS_GPR(sel))
				{
					uint32_t r = GPU7_ALU_SRC_GET_GPR_INDEX(sel);
					val = ir.Bitcast(ReadGroupGpr(r, chan), fetchType);
				}
				else if (GPU7_ALU_SRC_IS_PV(sel))
				{
					SsaId pv = (prevPV[chan] != kInvalidSsa) ? prevPV[chan] : ir.ConstF32(0.0f);
					val = ir.Bitcast(pv, fetchType);
				}
				else if (GPU7_ALU_SRC_IS_PS(sel))
				{
					SsaId ps = (prevPS != kInvalidSsa) ? prevPS : ir.ConstF32(0.0f);
					val = ir.Bitcast(ps, fetchType);
				}
				else if (GPU7_ALU_SRC_IS_CONST_0F(sel))
				{
					outIsConstOrLit = true;
					val = ir.Bitcast(ir.ConstF32(0.0f), fetchType);
				}
				else if (GPU7_ALU_SRC_IS_CONST_1F(sel))
				{
					outIsConstOrLit = true;
					val = ir.Bitcast(ir.ConstF32(1.0f), fetchType);
				}
				else if (GPU7_ALU_SRC_IS_CONST_0_5F(sel))
				{
					outIsConstOrLit = true;
					val = ir.Bitcast(ir.ConstF32(0.5f), fetchType);
				}
				else if (GPU7_ALU_SRC_IS_CONST_1I(sel))
				{
					outIsConstOrLit = true;
					val = ir.Bitcast(ir.ConstI32(1), fetchType);
				}
				else if (GPU7_ALU_SRC_IS_CONST_M1I(sel))
				{
					outIsConstOrLit = true;
					val = ir.Bitcast(ir.ConstI32(-1), fetchType);
				}
				else if (GPU7_ALU_SRC_IS_LITERAL(sel))
				{
					outIsConstOrLit = true;
					uint32_t bits = inst.literalData.w[chan];
					val = ir.Bitcast(ir.ConstU32(bits), fetchType);
				}
				else if (GPU7_ALU_SRC_IS_CFILE(sel) || GPU7_ALU_SRC_IS_CBANK0(sel) || GPU7_ALU_SRC_IS_CBANK1(sel))
				{
					bool isCfile = GPU7_ALU_SRC_IS_CFILE(sel);
					uint32_t offset = 0;
					uint32_t bankIdx = 0;
					if (isCfile)
					{
						offset = GPU7_ALU_SRC_GET_CFILE_INDEX(sel);
					}
					else if (GPU7_ALU_SRC_IS_CBANK0(sel))
					{
						offset = GPU7_ALU_SRC_GET_CBANK0_INDEX(sel) + inst.cfInstruction->cBank0AddrBase;
						bankIdx = inst.cfInstruction->cBank0Index;
					}
					else
					{
						offset = GPU7_ALU_SRC_GET_CBANK1_INDEX(sel) + inst.cfInstruction->cBank1AddrBase;
						bankIdx = inst.cfInstruction->cBank1Index;
					}

					SsaId dynIdx = kInvalidSsa;
					if (op.rel != 0)
					{
						if (inst.indexMode <= GPU7_INDEX_AR_W)
							dynIdx = ir.EmitBinary(IrOp::IAdd, ValType::I32, ReadAr(inst.indexMode), ir.ConstI32(static_cast<int32_t>(offset)));
						else
							return kInvalidSsa;
					}

					if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_REMAPPED)
					{
						if (op.rel != 0)
							return kInvalidSsa;
						int32_t mappedIdx = -1;
						for (const auto& e : shader->list_remappedUniformEntries)
						{
							if (isCfile)
							{
								if (e.isRegister && e.index == static_cast<sint32>(offset)) { mappedIdx = e.mappedIndex; break; }
							}
							else
							{
								if (!e.isRegister && e.kcacheBankId == static_cast<sint32>(bankIdx) && e.index == static_cast<sint32>(offset)) { mappedIdx = e.mappedIndex; break; }
							}
						}
						if (mappedIdx < 0)
							return kInvalidSsa;
						val = ir.Bitcast(LoadUfScalar(UfMemberKind::Remapped, static_cast<uint32_t>(mappedIdx), chan), fetchType);
					}
					else if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CFILE)
					{
						val = ir.Bitcast(LoadUfScalar(UfMemberKind::UniformRegister, offset, chan, dynIdx), fetchType);
					}
					else if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
					{
						val = ir.Bitcast(LoadCbankScalar(bankIdx, offset, chan, dynIdx), fetchType);
					}
					else
					{
						return kInvalidSsa;
					}
				}
				else
				{
					return kInvalidSsa;
				}

				if (op.abs != 0)
					val = ir.EmitUnary(IrOp::FAbs, ValType::F32, val);
				if (op.neg != 0)
					val = ir.EmitUnary(IrOp::FNeg, ValType::F32, val);
				return ir.Bitcast(val, reqType);
			}

			SsaId ApplyOmodAndClamp(const LatteDecompilerALUInstruction& inst, SsaId val)
			{
				if (inst.omod != ALU_OMOD_NONE)
				{
					SsaId fv = ir.AsF32(val);
					if (inst.omod == ALU_OMOD_MUL2)
						fv = ir.EmitBinary(IrOp::FMul, ValType::F32, fv, ir.ConstF32(2.0f));
					else if (inst.omod == ALU_OMOD_MUL4)
						fv = ir.EmitBinary(IrOp::FMul, ValType::F32, fv, ir.ConstF32(4.0f));
					else if (inst.omod == ALU_OMOD_DIV2)
						fv = ir.EmitBinary(IrOp::FDiv, ValType::F32, fv, ir.ConstF32(2.0f));
					val = fv;
				}
				if (inst.destClamp != 0)
				{
					// Match LatteDecompilerEmitGLSL: float results use plain clamp(v, 0.0, 1.0)
					// so hardware quiet NaNs (notably 0x7FFFFFFF on NVIDIA) are never mistaken for
					// INT_MAX and mapped to 1.0f. Only integer-typed outputs need the clampFI32
					// sentinel mapping (0x7FFFFFFF -> 1.0, 0xFFFFFFFF -> 0.0).
					SsaId fv = ir.AsF32(val);
					SsaId clamped = ir.EmitTernary(IrOp::FClamp, ValType::F32, fv, ir.ConstF32(0.0f), ir.ConstF32(1.0f));
					if (ir.TypeOf(val) != ValType::F32)
					{
						SsaId iv = ir.AsI32(val);
						SsaId isAllOnes = ir.EmitBinary(IrOp::IEq, ValType::Bool, iv, ir.ConstI32(-1));
						SsaId isMaxInt = ir.EmitBinary(IrOp::IEq, ValType::Bool, iv, ir.ConstI32(0x7FFFFFFF));
						SsaId t = ir.EmitSelect(isAllOnes, ir.ConstF32(0.0f), clamped);
						val = ir.EmitSelect(isMaxInt, ir.ConstF32(1.0f), t);
					}
					else
					{
						val = clamped;
					}
				}
				return val;
			}

			void RecordAluOutput(const LatteDecompilerALUInstruction& inst, SsaId val)
			{
				if (inst.aluUnit < 4)
					curPV[inst.aluUnit] = val;
				else if (inst.aluUnit == 4)
					curPS = val;

				if (inst.writeMask != 0)
					pendingWrites.push_back({ static_cast<uint8_t>(inst.destGpr), static_cast<uint8_t>(inst.destElem), val });
			}

			bool EmitAluReduction(const LatteDecompilerALUInstruction* r[4])
			{
				bool dummy = false;
				if (!r[0]->isOP3 && (r[0]->opcode == ALU_OP2_INST_DOT4 || r[0]->opcode == ALU_OP2_INST_DOT4_IEEE))
				{
					SsaId acc = kInvalidSsa;
					for (int k = 0; k < 4; k++)
					{
						SsaId a = ReadAluSource(*r[k], 0, ValType::F32, dummy);
						SsaId b = ReadAluSource(*r[k], 1, ValType::F32, dummy);
						if (a == kInvalidSsa || b == kInvalidSsa)
							return Reject("bad_dot4_src");
						SsaId p = ir.EmitBinary(IrOp::FMul, ValType::F32, a, b);
						acc = (k == 0) ? p : ir.EmitBinary(IrOp::FAdd, ValType::F32, acc, p);
					}
					SsaId res = ApplyOmodAndClamp(*r[0], acc);
					for (int k = 0; k < 4; k++)
					{
						curPV[k] = res;
						if (r[k]->writeMask != 0)
							pendingWrites.push_back({ static_cast<uint8_t>(r[k]->destGpr), static_cast<uint8_t>(r[k]->destElem), res });
					}
					return true;
				}
				else if (!r[0]->isOP3 && r[0]->opcode == ALU_OP2_INST_CUBE)
				{
					// redcCUBE: x = src1[1], y = src1[0], z = src0[0]
					SsaId x = ReadAluSource(*r[1], 1, ValType::F32, dummy);
					SsaId y = ReadAluSource(*r[0], 1, ValType::F32, dummy);
					SsaId z = ReadAluSource(*r[0], 0, ValType::F32, dummy);
					if (x == kInvalidSsa || y == kInvalidSsa || z == kInvalidSsa)
						return Reject("bad_cube_src");

					SsaId ax = ir.EmitUnary(IrOp::FAbs, ValType::F32, x);
					SsaId ay = ir.EmitUnary(IrOp::FAbs, ValType::F32, y);
					SsaId az = ir.EmitUnary(IrOp::FAbs, ValType::F32, z);
					SsaId zero = ir.ConstF32(0.0f);
					SsaId two = ir.ConstF32(2.0f);
					SsaId nx = ir.EmitUnary(IrOp::FNeg, ValType::F32, x);
					SsaId ny = ir.EmitUnary(IrOp::FNeg, ValType::F32, y);
					SsaId nz = ir.EmitUnary(IrOp::FNeg, ValType::F32, z);

					SsaId zMajor = ir.EmitBinary(IrOp::LogAnd, ValType::Bool,
						ir.EmitBinary(IrOp::FOGe, ValType::Bool, az, ax),
						ir.EmitBinary(IrOp::FOGe, ValType::Bool, az, ay));
					SsaId yMajor = ir.EmitBinary(IrOp::FOGe, ValType::Bool, ay, ax);

					SsaId zNeg = ir.EmitBinary(IrOp::FOLt, ValType::Bool, z, zero);
					SsaId yNeg = ir.EmitBinary(IrOp::FOLt, ValType::Bool, y, zero);
					SsaId xNeg = ir.EmitBinary(IrOp::FOLt, ValType::Bool, x, zero);

					// Z major: (-y, z<0 ? -x : x, z*2, z<0 ? 5.0 : 4.0)
					SsaId zS = ny;
					SsaId zT = ir.EmitSelect(zNeg, nx, x);
					SsaId zM = ir.EmitBinary(IrOp::FMul, ValType::F32, z, two);
					SsaId zF = ir.EmitSelect(zNeg, ir.ConstF32(5.0f), ir.ConstF32(4.0f));

					// Y major: (y<0 ? -z : z, x, y*2, y<0 ? 3.0 : 2.0)
					SsaId yS = ir.EmitSelect(yNeg, nz, z);
					SsaId yT = x;
					SsaId yM = ir.EmitBinary(IrOp::FMul, ValType::F32, y, two);
					SsaId yF = ir.EmitSelect(yNeg, ir.ConstF32(3.0f), ir.ConstF32(2.0f));

					// X major: (-y, x<0 ? z : -z, x*2, x<0 ? 1.0 : 0.0)
					SsaId xS = ny;
					SsaId xT = ir.EmitSelect(xNeg, z, nz);
					SsaId xM = ir.EmitBinary(IrOp::FMul, ValType::F32, x, two);
					SsaId xF = ir.EmitSelect(xNeg, ir.ConstF32(1.0f), ir.ConstF32(0.0f));

					SsaId out[4] = {
						ir.EmitSelect(zMajor, zS, ir.EmitSelect(yMajor, yS, xS)),
						ir.EmitSelect(zMajor, zT, ir.EmitSelect(yMajor, yT, xT)),
						ir.EmitSelect(zMajor, zM, ir.EmitSelect(yMajor, yM, xM)),
						ir.EmitSelect(zMajor, zF, ir.EmitSelect(yMajor, yF, xF)),
					};

					for (int k = 0; k < 4; k++)
					{
						SsaId v = ApplyOmodAndClamp(*r[k], out[k]);
						curPV[k] = v;
						if (r[k]->writeMask != 0)
							pendingWrites.push_back({ static_cast<uint8_t>(r[k]->destGpr), static_cast<uint8_t>(r[k]->destElem), v });
					}
					return true;
				}
				return Reject("unsupported_reduction");
			}

			bool EmitAluInst(const LatteDecompilerCFInstruction& cf, const LatteDecompilerALUInstruction& inst)
			{
				if (inst.destRel != 0)
					return Reject("alu_dest_rel");

				bool c0 = false, c1 = false, c2 = false;

				if (inst.isOP3)
				{
					switch (inst.opcode)
					{
					case ALU_OP3_INST_MULADD:
					case ALU_OP3_INST_MULADD_M2:
					case ALU_OP3_INST_MULADD_M4:
					case ALU_OP3_INST_MULADD_D2:
					case ALU_OP3_INST_MULADD_IEEE:
					{
						SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
						SsaId b = ReadAluSource(inst, 1, ValType::F32, c1);
						SsaId c = ReadAluSource(inst, 2, ValType::F32, c2);
						if (a == kInvalidSsa || b == kInvalidSsa || c == kInvalidSsa) return Reject("bad_op3_src");
						bool useStrict = strictMul && (inst.opcode != ALU_OP3_INST_MULADD_IEEE) && !c0 && !c1;
						SsaId prod = ir.EmitFMulNonIEEE(a, b, useStrict);
						SsaId sum = ir.EmitBinary(IrOp::FAdd, ValType::F32, prod, c);
						if (inst.opcode == ALU_OP3_INST_MULADD_M2)
							sum = ir.EmitBinary(IrOp::FMul, ValType::F32, sum, ir.ConstF32(2.0f));
						else if (inst.opcode == ALU_OP3_INST_MULADD_M4)
							sum = ir.EmitBinary(IrOp::FMul, ValType::F32, sum, ir.ConstF32(4.0f));
						else if (inst.opcode == ALU_OP3_INST_MULADD_D2)
							sum = ir.EmitBinary(IrOp::FDiv, ValType::F32, sum, ir.ConstF32(2.0f));
						RecordAluOutput(inst, ApplyOmodAndClamp(inst, sum));
						return true;
					}
					case ALU_OP3_INST_CMOVE:
					case ALU_OP3_INST_CMOVGT:
					case ALU_OP3_INST_CMOVGE:
					{
						SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
						SsaId b = ReadAluSource(inst, 1, ValType::F32, c1);
						SsaId c = ReadAluSource(inst, 2, ValType::F32, c2);
						if (a == kInvalidSsa || b == kInvalidSsa || c == kInvalidSsa) return Reject("bad_cmov_src");
						IrOp cmp = (inst.opcode == ALU_OP3_INST_CMOVE) ? IrOp::FOEq :
							((inst.opcode == ALU_OP3_INST_CMOVGT) ? IrOp::FOGt : IrOp::FOGe);
						SsaId cond = ir.EmitBinary(cmp, ValType::Bool, a, ir.ConstF32(0.0f));
						RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitSelect(cond, b, c)));
						return true;
					}
					case ALU_OP3_INST_CNDE_INT:
					case ALU_OP3_INST_CNDGT_INT:
					case ALU_OP3_INST_CMOVGE_INT:
					{
						SsaId a = ReadAluSource(inst, 0, ValType::I32, c0);
						SsaId b = ReadAluSource(inst, 1, ValType::I32, c1);
						SsaId c = ReadAluSource(inst, 2, ValType::I32, c2);
						if (a == kInvalidSsa || b == kInvalidSsa || c == kInvalidSsa) return Reject("bad_cndint_src");
						IrOp cmp = (inst.opcode == ALU_OP3_INST_CNDE_INT) ? IrOp::IEq :
							((inst.opcode == ALU_OP3_INST_CNDGT_INT) ? IrOp::SGt : IrOp::SGe);
						SsaId cond = ir.EmitBinary(cmp, ValType::Bool, a, ir.ConstI32(0));
						RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitSelect(cond, b, c)));
						return true;
					}
					default:
						return Reject("unsupported_op3");
					}
				}

				// OP2 instructions
				switch (inst.opcode)
				{
				case ALU_OP2_INST_NOP:
					return true;
				case ALU_OP2_INST_MOV:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_mov_src");
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, a));
					return true;
				}
				case ALU_OP2_INST_MOVA_FLOOR:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_mova_src");
					SsaId fl = ir.EmitUnary(IrOp::FFloor, ValType::F32, a);
					SsaId inRange = ir.EmitBinary(IrOp::LogAnd, ValType::Bool,
						ir.EmitBinary(IrOp::FOGe, ValType::Bool, fl, ir.ConstF32(-256.0f)),
						ir.EmitBinary(IrOp::FOLe, ValType::Bool, fl, ir.ConstF32(255.0f)));
					SsaId clamped = ir.EmitSelect(inRange, fl, ir.ConstF32(-256.0f));
					WriteAr(inst.destElem, ir.EmitUnary(IrOp::F32ToI32, ValType::I32, clamped));
					RecordAluOutput(inst, clamped);
					return true;
				}
				case ALU_OP2_INST_MOVA_INT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::I32, c0);
					if (a == kInvalidSsa) return Reject("bad_movai_src");
					SsaId inRange = ir.EmitBinary(IrOp::LogAnd, ValType::Bool,
						ir.EmitBinary(IrOp::SGe, ValType::Bool, a, ir.ConstI32(-256)),
						ir.EmitBinary(IrOp::SLe, ValType::Bool, a, ir.ConstI32(255)));
					SsaId clamped = ir.EmitSelect(inRange, a, ir.ConstI32(-256));
					WriteAr(inst.destElem, clamped);
					RecordAluOutput(inst, clamped);
					return true;
				}
				case ALU_OP2_INST_ADD:
				case ALU_OP2_INST_MUL_IEEE:
				case ALU_OP2_INST_MAX:
				case ALU_OP2_INST_MIN:
				case ALU_OP2_INST_MAX_DX10:
				case ALU_OP2_INST_MIN_DX10:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					SsaId b = ReadAluSource(inst, 1, ValType::F32, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_fbin_src");
					IrOp op = (inst.opcode == ALU_OP2_INST_ADD) ? IrOp::FAdd :
						(inst.opcode == ALU_OP2_INST_MUL_IEEE) ? IrOp::FMul :
						(inst.opcode == ALU_OP2_INST_MAX || inst.opcode == ALU_OP2_INST_MAX_DX10) ? IrOp::FMax : IrOp::FMin;
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitBinary(op, ValType::F32, a, b)));
					return true;
				}
				case ALU_OP2_INST_MUL:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					SsaId b = ReadAluSource(inst, 1, ValType::F32, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_mul_src");
					bool useStrict = strictMul && !c0 && !c1;
					SsaId r = ir.EmitFMulNonIEEE(a, b, useStrict);
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, r));
					return true;
				}
				case ALU_OP2_INST_FLOOR:
				case ALU_OP2_INST_FRACT:
				case ALU_OP2_INST_TRUNC:
				case ALU_OP2_INST_RNDNE:
				case ALU_OP2_INST_EXP_IEEE:
				case ALU_OP2_INST_SQRT_IEEE:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_fun_src");
					IrOp op = (inst.opcode == ALU_OP2_INST_FLOOR) ? IrOp::FFloor :
						(inst.opcode == ALU_OP2_INST_FRACT) ? IrOp::FFract :
						(inst.opcode == ALU_OP2_INST_TRUNC) ? IrOp::FTrunc :
						(inst.opcode == ALU_OP2_INST_RNDNE) ? IrOp::FRoundEven :
						(inst.opcode == ALU_OP2_INST_EXP_IEEE) ? IrOp::FExp2 : IrOp::FSqrt;
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitUnary(op, ValType::F32, a)));
					return true;
				}
				case ALU_OP2_INST_SIN:
				case ALU_OP2_INST_COS:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_trig_src");
					SsaId rad = ir.EmitBinary(IrOp::FDiv, ValType::F32, a, ir.ConstF32(0.1591549367f));
					SsaId r = ir.EmitUnary(inst.opcode == ALU_OP2_INST_SIN ? IrOp::FSin : IrOp::FCos, ValType::F32, rad);
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, r));
					return true;
				}
				case ALU_OP2_INST_LOG_CLAMPED:
				case ALU_OP2_INST_LOG_IEEE:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_log_src");
					SsaId pos = ir.EmitBinary(IrOp::FMax, ValType::F32, ir.ConstF32(0.0f), a);
					SsaId r = ir.EmitUnary(IrOp::FLog2, ValType::F32, pos);
					if (inst.opcode == ALU_OP2_INST_LOG_CLAMPED)
					{
						SsaId inf = ir.EmitUnary(IrOp::FIsInf, ValType::Bool, r);
						r = ir.EmitSelect(inf, ir.ConstF32(-3.40282347e+38f), r);
					}
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, r));
					return true;
				}
				case ALU_OP2_INST_RECIP_IEEE:
				case ALU_OP2_INST_RECIP_CLAMPED:
				case ALU_OP2_INST_RECIP_FF:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_rcp_src");
					SsaId r = ir.EmitBinary(IrOp::FDiv, ValType::F32, ir.ConstF32(1.0f), a);
					if (inst.opcode == ALU_OP2_INST_RECIP_CLAMPED)
					{
						SsaId inf = ir.EmitUnary(IrOp::FIsInf, ValType::Bool, r);
						SsaId sgn = ir.EmitBinary(IrOp::BitAnd, ValType::U32, ir.AsU32(r), ir.ConstU32(0x80000000u));
						SsaId clampedInf = ir.AsF32(ir.EmitBinary(IrOp::BitOr, ValType::U32, sgn, ir.ConstU32(0x7f7fffffu)));
						r = ir.EmitSelect(inf, clampedInf, r);
					}
					else if (inst.opcode == ALU_OP2_INST_RECIP_FF)
					{
						SsaId inf = ir.EmitUnary(IrOp::FIsInf, ValType::Bool, r);
						SsaId signedZero = ir.AsF32(ir.EmitBinary(IrOp::BitAnd, ValType::U32, ir.AsU32(r), ir.ConstU32(0x80000000u)));
						r = ir.EmitSelect(inf, signedZero, r);
					}
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, r));
					return true;
				}
				case ALU_OP2_INST_RECIPSQRT_IEEE:
				case ALU_OP2_INST_RECIPSQRT_CLAMPED:
				case ALU_OP2_INST_RECIPSQRT_FF:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_rsq_src");
					SsaId r = ir.EmitBinary(IrOp::FDiv, ValType::F32, ir.ConstF32(1.0f), ir.EmitUnary(IrOp::FSqrt, ValType::F32, a));
					if (inst.opcode == ALU_OP2_INST_RECIPSQRT_CLAMPED)
					{
						SsaId inf = ir.EmitUnary(IrOp::FIsInf, ValType::Bool, r);
						SsaId sgn = ir.EmitBinary(IrOp::BitAnd, ValType::U32, ir.AsU32(r), ir.ConstU32(0x80000000u));
						SsaId clampedInf = ir.AsF32(ir.EmitBinary(IrOp::BitOr, ValType::U32, sgn, ir.ConstU32(0x7f7fffffu)));
						r = ir.EmitSelect(inf, clampedInf, r);
					}
					else if (inst.opcode == ALU_OP2_INST_RECIPSQRT_FF)
					{
						SsaId inf = ir.EmitUnary(IrOp::FIsInf, ValType::Bool, r);
						SsaId signedZero = ir.AsF32(ir.EmitBinary(IrOp::BitAnd, ValType::U32, ir.AsU32(r), ir.ConstU32(0x80000000u)));
						r = ir.EmitSelect(inf, signedZero, r);
					}
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, r));
					return true;
				}
				case ALU_OP2_INST_FLT_TO_INT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_f2i_src");
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitUnary(IrOp::F32ToI32, ValType::I32, a)));
					return true;
				}
				case ALU_OP2_INST_FLT_TO_UINT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					if (a == kInvalidSsa) return Reject("bad_f2u_src");
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitUnary(IrOp::F32ToU32, ValType::U32, a)));
					return true;
				}
				case ALU_OP2_INST_INT_TO_FLOAT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::I32, c0);
					if (a == kInvalidSsa) return Reject("bad_i2f_src");
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitUnary(IrOp::I32ToF32, ValType::F32, a)));
					return true;
				}
				case ALU_OP2_INST_UINT_TO_FLOAT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::U32, c0);
					if (a == kInvalidSsa) return Reject("bad_u2f_src");
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitUnary(IrOp::U32ToF32, ValType::F32, a)));
					return true;
				}
				case ALU_OP2_INST_AND_INT:
				case ALU_OP2_INST_OR_INT:
				case ALU_OP2_INST_XOR_INT:
				case ALU_OP2_INST_ADD_INT:
				case ALU_OP2_INST_SUB_INT:
				case ALU_OP2_INST_MULLO_INT:
				case ALU_OP2_INST_MAX_INT:
				case ALU_OP2_INST_MIN_INT:
				case ALU_OP2_INST_LSHL_INT:
				case ALU_OP2_INST_ASHR_INT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::I32, c0);
					SsaId b = ReadAluSource(inst, 1, ValType::I32, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_ibin_src");
					IrOp op = (inst.opcode == ALU_OP2_INST_AND_INT) ? IrOp::BitAnd :
						(inst.opcode == ALU_OP2_INST_OR_INT) ? IrOp::BitOr :
						(inst.opcode == ALU_OP2_INST_XOR_INT) ? IrOp::BitXor :
						(inst.opcode == ALU_OP2_INST_ADD_INT) ? IrOp::IAdd :
						(inst.opcode == ALU_OP2_INST_SUB_INT) ? IrOp::ISub :
						(inst.opcode == ALU_OP2_INST_MULLO_INT) ? IrOp::IMul :
						(inst.opcode == ALU_OP2_INST_MAX_INT) ? IrOp::SMax :
						(inst.opcode == ALU_OP2_INST_MIN_INT) ? IrOp::SMin :
						(inst.opcode == ALU_OP2_INST_LSHL_INT) ? IrOp::Shl : IrOp::AShr;
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitBinary(op, ValType::I32, a, b)));
					return true;
				}
				case ALU_OP2_INST_NOT_INT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::I32, c0);
					if (a == kInvalidSsa) return Reject("bad_not_src");
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitUnary(IrOp::BitNot, ValType::I32, a)));
					return true;
				}
				case ALU_OP2_INST_MULLO_UINT:
				case ALU_OP2_INST_MAX_UINT:
				case ALU_OP2_INST_MIN_UINT:
				case ALU_OP2_INST_LSHR_INT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::U32, c0);
					SsaId b = ReadAluSource(inst, 1, ValType::U32, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_ubin_src");
					IrOp op = (inst.opcode == ALU_OP2_INST_MULLO_UINT) ? IrOp::IMul :
						(inst.opcode == ALU_OP2_INST_MAX_UINT) ? IrOp::UMax :
						(inst.opcode == ALU_OP2_INST_MIN_UINT) ? IrOp::UMin : IrOp::LShr;
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitBinary(op, ValType::U32, a, b)));
					return true;
				}
				case ALU_OP2_INST_SETE:
				case ALU_OP2_INST_SETGT:
				case ALU_OP2_INST_SETGE:
				case ALU_OP2_INST_SETNE:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					SsaId b = ReadAluSource(inst, 1, ValType::F32, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_fset_src");
					IrOp cmp = (inst.opcode == ALU_OP2_INST_SETE) ? IrOp::FOEq :
						(inst.opcode == ALU_OP2_INST_SETGT) ? IrOp::FOGt :
						(inst.opcode == ALU_OP2_INST_SETGE) ? IrOp::FOGe : IrOp::FONe;
					SsaId cond = ir.EmitBinary(cmp, ValType::Bool, a, b);
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitSelect(cond, ir.ConstF32(1.0f), ir.ConstF32(0.0f))));
					return true;
				}
				case ALU_OP2_INST_SETE_DX10:
				case ALU_OP2_INST_SETGT_DX10:
				case ALU_OP2_INST_SETGE_DX10:
				case ALU_OP2_INST_SETNE_DX10:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::F32, c0);
					SsaId b = ReadAluSource(inst, 1, ValType::F32, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_fset10_src");
					IrOp cmp = (inst.opcode == ALU_OP2_INST_SETE_DX10) ? IrOp::FOEq :
						(inst.opcode == ALU_OP2_INST_SETGT_DX10) ? IrOp::FOGt :
						(inst.opcode == ALU_OP2_INST_SETGE_DX10) ? IrOp::FOGe : IrOp::FONe;
					SsaId cond = ir.EmitBinary(cmp, ValType::Bool, a, b);
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitSelect(cond, ir.ConstI32(-1), ir.ConstI32(0))));
					return true;
				}
				case ALU_OP2_INST_SETE_INT:
				case ALU_OP2_INST_SETNE_INT:
				case ALU_OP2_INST_SETGT_INT:
				case ALU_OP2_INST_SETGE_INT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::I32, c0);
					SsaId b = ReadAluSource(inst, 1, ValType::I32, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_iset_src");
					IrOp cmp = (inst.opcode == ALU_OP2_INST_SETE_INT) ? IrOp::IEq :
						(inst.opcode == ALU_OP2_INST_SETNE_INT) ? IrOp::INe :
						(inst.opcode == ALU_OP2_INST_SETGT_INT) ? IrOp::SGt : IrOp::SGe;
					SsaId cond = ir.EmitBinary(cmp, ValType::Bool, a, b);
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitSelect(cond, ir.ConstI32(-1), ir.ConstI32(0))));
					return true;
				}
				case ALU_OP2_INST_SETGT_UINT:
				case ALU_OP2_INST_SETGE_UINT:
				{
					SsaId a = ReadAluSource(inst, 0, ValType::U32, c0);
					SsaId b = ReadAluSource(inst, 1, ValType::U32, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_uset_src");
					IrOp cmp = (inst.opcode == ALU_OP2_INST_SETGT_UINT) ? IrOp::UGt : IrOp::UGe;
					SsaId cond = ir.EmitBinary(cmp, ValType::Bool, a, b);
					RecordAluOutput(inst, ApplyOmodAndClamp(inst, ir.EmitSelect(cond, ir.ConstI32(-1), ir.ConstI32(0))));
					return true;
				}
				case ALU_OP2_INST_PRED_SETE:
				case ALU_OP2_INST_PRED_SETGT:
				case ALU_OP2_INST_PRED_SETGE:
				case ALU_OP2_INST_PRED_SETNE:
				case ALU_OP2_INST_PRED_SETE_INT:
				case ALU_OP2_INST_PRED_SETGT_INT:
				case ALU_OP2_INST_PRED_SETGE_INT:
				case ALU_OP2_INST_PRED_SETNE_INT:
				{
					bool isInt = (inst.opcode == ALU_OP2_INST_PRED_SETE_INT || inst.opcode == ALU_OP2_INST_PRED_SETGT_INT ||
						inst.opcode == ALU_OP2_INST_PRED_SETGE_INT || inst.opcode == ALU_OP2_INST_PRED_SETNE_INT);
					ValType t = isInt ? ValType::I32 : ValType::F32;
					SsaId a = ReadAluSource(inst, 0, t, c0);
					SsaId b = ReadAluSource(inst, 1, t, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_pred_src");
					IrOp cmp = IrOp::FOEq;
					if (inst.opcode == ALU_OP2_INST_PRED_SETE) cmp = IrOp::FOEq;
					else if (inst.opcode == ALU_OP2_INST_PRED_SETGT) cmp = IrOp::FOGt;
					else if (inst.opcode == ALU_OP2_INST_PRED_SETGE) cmp = IrOp::FOGe;
					else if (inst.opcode == ALU_OP2_INST_PRED_SETNE) cmp = IrOp::FONe;
					else if (inst.opcode == ALU_OP2_INST_PRED_SETE_INT) cmp = IrOp::IEq;
					else if (inst.opcode == ALU_OP2_INST_PRED_SETGT_INT) cmp = IrOp::SGt;
					else if (inst.opcode == ALU_OP2_INST_PRED_SETGE_INT) cmp = IrOp::SGe;
					else cmp = IrOp::INe;
					SsaId pred = ir.EmitBinary(cmp, ValType::Bool, a, b);

					if (cf.type == GPU7_CF_INST_ALU_PUSH_BEFORE)
					{
						int d = cf.activeStackDepth;
						ir.EmitVarStore(activeStackVar[d], pred);
						if (depth0AlwaysActive && d == 1)
						{
							ir.EmitVarStore(activeStackCVar[2], pred);
						}
						else
						{
							SsaId parentC = ir.EmitVarLoad(activeStackCVar[d]);
							ir.EmitVarStore(activeStackCVar[d + 1], ir.EmitBinary(IrOp::LogAnd, ValType::Bool, pred, parentC));
						}
					}
					else if (cf.type == GPU7_CF_INST_ALU_BREAK)
					{
						if (inst.updateExecuteMask)
						{
							SsaId curBrk = ir.EmitVarLoad(aluBreakVar);
							SsaId newBrk = ir.EmitBinary(IrOp::LogOr, ValType::Bool, curBrk, ir.EmitUnary(IrOp::LogNot, ValType::Bool, pred));
							ir.EmitVarStore(aluBreakVar, newBrk);
						}
					}
					else
					{
						return Reject("pred_unexpected_cf");
					}
					return true;
				}
				case ALU_OP2_INST_KILLE:
				case ALU_OP2_INST_KILLGT:
				case ALU_OP2_INST_KILLGE:
				case ALU_OP2_INST_KILLE_INT:
				case ALU_OP2_INST_KILLGT_INT:
				case ALU_OP2_INST_KILLNE_INT:
				{
					bool isInt = (inst.opcode == ALU_OP2_INST_KILLE_INT || inst.opcode == ALU_OP2_INST_KILLGT_INT || inst.opcode == ALU_OP2_INST_KILLNE_INT);
					ValType t = isInt ? ValType::I32 : ValType::F32;
					SsaId a = ReadAluSource(inst, 0, t, c0);
					SsaId b = ReadAluSource(inst, 1, t, c1);
					if (a == kInvalidSsa || b == kInvalidSsa) return Reject("bad_kill_src");
					IrOp cmp = (inst.opcode == ALU_OP2_INST_KILLE) ? IrOp::FOEq :
						(inst.opcode == ALU_OP2_INST_KILLGT) ? IrOp::FOGt :
						(inst.opcode == ALU_OP2_INST_KILLGE) ? IrOp::FOGe :
						(inst.opcode == ALU_OP2_INST_KILLE_INT) ? IrOp::IEq :
						(inst.opcode == ALU_OP2_INST_KILLGT_INT) ? IrOp::SGt : IrOp::INe;
					SsaId cond = ir.EmitBinary(cmp, ValType::Bool, a, b);
					IrInst d{}; d.op = IrOp::DiscardIf; d.numArgs = 1; d.args[0] = cond;
					ir.EmitRaw(d);
					return true;
				}
				default:
					return Reject("unsupported_op2");
				}
			}

			bool EmitAluClause(const LatteDecompilerCFInstruction& cf)
			{
				prevPV.fill(kInvalidSsa);
				prevPS = kInvalidSsa;
				size_t n = cf.instructionsALU.size();
				size_t i = 0;
				while (i < n)
				{
					uint32_t grpIdx = cf.instructionsALU[i].instructionGroupIndex;
					curPV.fill(kInvalidSsa);
					curPS = kInvalidSsa;
					pendingWrites.clear();
					// Snapshot only GPRs read in this group (lazy via groupSnapshotValid)
					for (size_t j = i; j < n && cf.instructionsALU[j].instructionGroupIndex == grpIdx; j++)
					{
						const auto& a = cf.instructionsALU[j];
						int nOps = a.isOP3 ? 3 : 2;
						for (int k = 0; k < nOps; k++)
						{
							if (GPU7_ALU_SRC_IS_GPR(a.sourceOperand[k].sel))
								groupSnapshotValid[GPU7_ALU_SRC_GET_GPR_INDEX(a.sourceOperand[k].sel)][a.sourceOperand[k].chan & 3u] = false;
						}
					}

					while (i < n && cf.instructionsALU[i].instructionGroupIndex == grpIdx)
					{
						const auto& a = cf.instructionsALU[i];
						bool isRedc = !a.isOP3 && (a.opcode == ALU_OP2_INST_DOT4 || a.opcode == ALU_OP2_INST_DOT4_IEEE || a.opcode == ALU_OP2_INST_CUBE);
						if (isRedc)
						{
							if (i + 4 > n)
								return Reject("short_reduction");
							const LatteDecompilerALUInstruction* r[4] = {
								&cf.instructionsALU[i], &cf.instructionsALU[i + 1], &cf.instructionsALU[i + 2], &cf.instructionsALU[i + 3]
							};
							if (!EmitAluReduction(r))
								return false;
							i += 4;
						}
						else
						{
							if (!EmitAluInst(cf, a))
								return false;
							i++;
						}
					}

					// Commit group writes
					for (const auto& w : pendingWrites)
						WriteGpr(w.gpr, w.chan, w.val);
					prevPV = curPV;
					prevPS = curPS;
				}
				return true;
			}

			SsaId ReadTexCoordComp(const LatteDecompilerTEXInstruction& t, int compIdx, ValType reqType)
			{
				sint8 sel = t.textureFetch.srcSel[compIdx];
				if (sel >= 0 && sel < 4)
					return ir.Bitcast(ReadGpr(static_cast<uint32_t>(t.srcGpr), static_cast<uint32_t>(sel)), reqType);
				if (sel == 4)
					return (reqType == ValType::I32) ? ir.ConstI32(0) : ir.ConstF32(0.0f);
				if (sel == 5)
					return (reqType == ValType::I32) ? ir.ConstI32(1) : ir.ConstF32(1.0f);
				return (reqType == ValType::I32) ? ir.ConstI32(0) : ir.ConstF32(0.0f);
			}

			void EmitCubeReverse(SsaId s, SsaId t, SsaId faceFloat, SsaId outDir[3])
			{
				SsaId c15 = ir.ConstF32(1.5f);
				SsaId c2 = ir.ConstF32(2.0f);
				SsaId one = ir.ConstF32(1.0f);
				SsaId negOne = ir.ConstF32(-1.0f);
				SsaId tcx = ir.EmitBinary(IrOp::FMul, ValType::F32, ir.EmitBinary(IrOp::FSub, ValType::F32, s, c15), c2);
				SsaId tcy = ir.EmitBinary(IrOp::FMul, ValType::F32, ir.EmitBinary(IrOp::FSub, ValType::F32, t, c15), c2);
				SsaId ntcx = ir.EmitUnary(IrOp::FNeg, ValType::F32, tcx);
				SsaId ntcy = ir.EmitUnary(IrOp::FNeg, ValType::F32, tcy);
				SsaId faceId = ir.EmitUnary(IrOp::F32ToI32, ValType::I32, faceFloat);

				SsaId f0 = ir.EmitBinary(IrOp::IEq, ValType::Bool, faceId, ir.ConstI32(0));
				SsaId f1 = ir.EmitBinary(IrOp::IEq, ValType::Bool, faceId, ir.ConstI32(1));
				SsaId f2 = ir.EmitBinary(IrOp::IEq, ValType::Bool, faceId, ir.ConstI32(2));
				SsaId f3 = ir.EmitBinary(IrOp::IEq, ValType::Bool, faceId, ir.ConstI32(3));
				SsaId f4 = ir.EmitBinary(IrOp::IEq, ValType::Bool, faceId, ir.ConstI32(4));

				// face 0: (1, -tcy, -tcx), 1: (-1, -tcy, tcx), 2: (tcx, 1, tcy),
				// 3: (tcx, -1, -tcy), 4: (tcx, -tcy, 1), 5: (-tcx, -tcy, -1)
				outDir[0] = ir.EmitSelect(f0, one, ir.EmitSelect(f1, negOne, ir.EmitSelect(f2, tcx, ir.EmitSelect(f3, tcx, ir.EmitSelect(f4, tcx, ntcx)))));
				outDir[1] = ir.EmitSelect(f0, ntcy, ir.EmitSelect(f1, ntcy, ir.EmitSelect(f2, one, ir.EmitSelect(f3, negOne, ntcy))));
				outDir[2] = ir.EmitSelect(f0, ntcx, ir.EmitSelect(f1, tcx, ir.EmitSelect(f2, tcy, ir.EmitSelect(f3, ntcy, ir.EmitSelect(f4, one, negOne)))));
			}

			bool EmitTexClause(const LatteDecompilerCFInstruction& cf)
			{
				for (const auto& t : cf.instructionsTEX)
				{
					if (t.opcode == GPU7_TEX_INST_VFETCH)
					{
						uint32_t bankIdx = static_cast<uint32_t>(t.textureFetch.textureIndex - 0x80);
						if (bankIdx >= LATTE_NUM_MAX_UNIFORM_BUFFERS)
							return Reject("vfetch_bad_bank");
						SsaId idx = ir.AsI32(ReadGpr(static_cast<uint32_t>(t.srcGpr), static_cast<uint32_t>(t.textureFetch.srcSel[0] & 3)));
						SsaId loaded[4]{ kInvalidSsa, kInvalidSsa, kInvalidSsa, kInvalidSsa };
						for (int f = 0; f < 4; f++)
						{
							if (t.dstSel[f] >= 0 && t.dstSel[f] < 4)
								loaded[f] = LoadCbankScalar(bankIdx, 0, static_cast<uint32_t>(t.dstSel[f]), idx);
						}
						for (int f = 0; f < 4; f++)
						{
							if (loaded[f] != kInvalidSsa)
								WriteGpr(static_cast<uint32_t>(t.dstGpr), static_cast<uint32_t>(f), loaded[f]);
						}
					}
					else if (t.opcode == GPU7_TEX_INST_SET_CUBEMAP_INDEX)
					{
						int tu = t.textureFetch.textureIndex;
						if (tu < 0 || tu >= LATTE_NUM_MAX_TEX_UNITS)
							return Reject("cube_idx_bad_unit");
						SsaId v = ReadGpr(static_cast<uint32_t>(t.srcGpr), static_cast<uint32_t>(t.textureFetch.srcSel[0] & 3));
						if (hasControlFlow)
						{
							if (cubeArrayIdxVar[tu] == 0xFFFFFFFFu)
								cubeArrayIdxVar[tu] = ir.AllocLocalVar(ValType::F32, 0u);
							ir.EmitVarStore(cubeArrayIdxVar[tu], v);
						}
						cubeArrayIdxSsa[tu] = v;
					}
					else if (t.opcode == GPU7_TEX_INST_GET_TEXTURE_RESINFO)
					{
						int tu = t.textureFetch.textureIndex;
						auto dim = shader->textureUnitDim[tu];
						IrInst ql{}; ql.op = IrOp::TexQueryLevels; ql.type = ValType::I32; ql.imm0 = static_cast<uint32_t>(tu);
						SsaId levels = ir.EmitRaw(ql);
						SsaId rawMip = ReadTexCoordComp(t, 3, ValType::I32);
						SsaId maxMip = ir.EmitBinary(IrOp::ISub, ValType::I32, levels, ir.ConstI32(1));
						SsaId mip = ir.EmitBinary(IrOp::SMax, ValType::I32, ir.ConstI32(0), ir.EmitBinary(IrOp::SMin, ValType::I32, rawMip, maxMip));
						auto qSz = [&](uint32_t c) -> SsaId {
							IrInst qs{}; qs.op = IrOp::TexQuerySize; qs.type = ValType::I32; qs.imm0 = static_cast<uint32_t>(tu); qs.imm1 = c; qs.numArgs = 1; qs.args[0] = mip;
							return ir.EmitRaw(qs);
						};
						SsaId info[4] = { ir.ConstI32(0), ir.ConstI32(0), ir.ConstI32(0), levels };
						info[0] = qSz(0);
						if (dim != Latte::E_DIM::DIM_1D)
							info[1] = qSz(1);
						if (dim == Latte::E_DIM::DIM_3D || dim == Latte::E_DIM::DIM_2D_ARRAY)
							info[2] = qSz(2);
						for (int f = 0; f < 4; f++)
						{
							sint8 ds = t.dstSel[f];
							if (ds == 7) continue;
							SsaId v = (ds < 4) ? info[ds] : ir.ConstI32(ds == 5 ? 1 : 0);
							WriteGpr(static_cast<uint32_t>(t.dstGpr), static_cast<uint32_t>(f), ir.AsF32(v));
						}
					}
					else if (t.opcode == GPU7_TEX_INST_SAMPLE || t.opcode == GPU7_TEX_INST_SAMPLE_L ||
						t.opcode == GPU7_TEX_INST_SAMPLE_LB || t.opcode == GPU7_TEX_INST_SAMPLE_LZ ||
						t.opcode == GPU7_TEX_INST_FETCH4)
					{
						if (t.opcode == GPU7_TEX_INST_SAMPLE &&
							t.textureFetch.unnormalized[0] && t.textureFetch.unnormalized[1] &&
							t.textureFetch.unnormalized[2] && t.textureFetch.unnormalized[3])
							return Reject("sample_unnormalized_rect");
						int tu = t.textureFetch.textureIndex;
						auto dim = shader->textureUnitDim[tu];
						bool hasOffset = (t.textureFetch.offsetX != 0 || t.textureFetch.offsetY != 0 || t.textureFetch.offsetZ != 0);
						if (hasOffset && dim == Latte::E_DIM::DIM_CUBEMAP)
							return Reject("cube_offset");
						if (t.opcode == GPU7_TEX_INST_FETCH4 && (hasOffset || dim == Latte::E_DIM::DIM_1D || dim == Latte::E_DIM::DIM_1D_ARRAY))
							return Reject("fetch4_unsupported");

						TexOpKind kind = TexOpKind::SampleImplicit;
						if (t.opcode == GPU7_TEX_INST_FETCH4) kind = TexOpKind::Gather;
						else if (t.opcode == GPU7_TEX_INST_SAMPLE_L || t.opcode == GPU7_TEX_INST_SAMPLE_LZ || isVS) kind = TexOpKind::SampleLod;
						else if (t.opcode == GPU7_TEX_INST_SAMPLE_LB) kind = TexOpKind::SampleBias;

						SsaId coords[4]{ kInvalidSsa, kInvalidSsa, kInvalidSsa, kInvalidSsa };
						uint8_t numArgs = 0;
						if (dim == Latte::E_DIM::DIM_1D)
						{
							coords[0] = ReadTexCoordComp(t, 0, ValType::F32);
							numArgs = 1;
						}
						else if (dim == Latte::E_DIM::DIM_2D || dim == Latte::E_DIM::DIM_2D_MSAA)
						{
							coords[0] = ReadTexCoordComp(t, 0, ValType::F32);
							coords[1] = ReadTexCoordComp(t, 1, ValType::F32);
							if (t.opcode == GPU7_TEX_INST_FETCH4)
							{
								SsaId bias = ir.ConstF32(0.0001f);
								coords[0] = ir.EmitBinary(IrOp::FAdd, ValType::F32, coords[0], bias);
								coords[1] = ir.EmitBinary(IrOp::FAdd, ValType::F32, coords[1], bias);
							}
							numArgs = 2;
						}
						else if (dim == Latte::E_DIM::DIM_3D || dim == Latte::E_DIM::DIM_2D_ARRAY)
						{
							coords[0] = ReadTexCoordComp(t, 0, ValType::F32);
							coords[1] = ReadTexCoordComp(t, 1, ValType::F32);
							coords[2] = ReadTexCoordComp(t, 2, ValType::F32);
							numArgs = 3;
						}
						else if (dim == Latte::E_DIM::DIM_CUBEMAP)
						{
							SsaId s = ReadTexCoordComp(t, 0, ValType::F32);
							SsaId tc = ReadTexCoordComp(t, 1, ValType::F32);
							SsaId face = ReadTexCoordComp(t, 2, ValType::F32);
							SsaId dir[3];
							EmitCubeReverse(s, tc, face, dir);
							SsaId layer = ir.ConstF32(0.0f);
							if (cubeArrayIdxVar[tu] != 0xFFFFFFFFu)
								layer = ir.EmitVarLoad(cubeArrayIdxVar[tu]);
							else if (cubeArrayIdxSsa[tu] != kInvalidSsa)
								layer = cubeArrayIdxSsa[tu];
							coords[0] = dir[0]; coords[1] = dir[1]; coords[2] = dir[2]; coords[3] = layer;
							numArgs = 4;
						}
						else
						{
							return Reject("unsupported_tex_dim");
						}

						// Extra lod / bias arg stored in extra slot? Note IrInst has 4 args; for CubeArray with Lod/Bias we reject if 5 needed
						if (kind == TexOpKind::SampleLod || kind == TexOpKind::SampleBias)
						{
							if (numArgs >= 4)
							{
								// For cubemap array with SAMPLE_LZ (lod=0.0) we can encode lod=0 in flags!
								if (t.opcode == GPU7_TEX_INST_SAMPLE_LZ || (isVS && t.opcode == GPU7_TEX_INST_SAMPLE))
								{
									// handled via bit 16 = lodIsConstZero!
								}
								else
								{
									return Reject("cube_explicit_lod");
								}
							}
							else
							{
								if (t.opcode == GPU7_TEX_INST_SAMPLE_LZ || (isVS && t.opcode == GPU7_TEX_INST_SAMPLE))
									coords[numArgs++] = ir.ConstF32(0.0f);
								else
									coords[numArgs++] = ReadTexCoordComp(t, 3, ValType::F32);
							}
						}

						bool lodConstZeroCube = (dim == Latte::E_DIM::DIM_CUBEMAP && kind == TexOpKind::SampleLod && numArgs == 4);
						IrInst ts{};
						ts.op = IrOp::TexSample;
						ts.type = ValType::F32; // represents vec4 result
						ts.imm0 = static_cast<uint32_t>(tu);
						ts.imm1 = static_cast<uint32_t>(kind) | (static_cast<uint32_t>(dim) << 8) | (hasOffset ? (1u << 16) : 0u) | (lodConstZeroCube ? (1u << 17) : 0u);
						int8_t ox = static_cast<int8_t>(t.textureFetch.offsetX / 2);
						int8_t oy = static_cast<int8_t>(t.textureFetch.offsetY / 2);
						int8_t oz = static_cast<int8_t>(t.textureFetch.offsetZ / 2);
						ts.imm2 = static_cast<uint32_t>(static_cast<uint8_t>(ox)) |
							(static_cast<uint32_t>(static_cast<uint8_t>(oy)) << 8) |
							(static_cast<uint32_t>(static_cast<uint8_t>(oz)) << 16);
						ts.numArgs = numArgs;
						for (uint8_t a = 0; a < numArgs; a++)
							ts.args[a] = coords[a];
						SsaId sampleId = ir.EmitRaw(ts);

						static constexpr uint8_t kFetch4Map[4] = { 2, 0, 1, 3 };
						SsaId extracted[4]{ kInvalidSsa, kInvalidSsa, kInvalidSsa, kInvalidSsa };
						for (int f = 0; f < 4; f++)
						{
							sint8 ds = t.dstSel[f];
							if (ds == 7) continue;
							if (ds >= 0 && ds < 4)
							{
								uint8_t elem = (t.opcode == GPU7_TEX_INST_FETCH4) ? kFetch4Map[ds] : static_cast<uint8_t>(ds);
								IrInst ex{};
								ex.op = IrOp::TexExtractChan;
								ex.type = ValType::F32;
								ex.imm0 = elem;
								ex.numArgs = 1;
								ex.args[0] = sampleId;
								extracted[f] = ir.EmitRaw(ex);
							}
							else if (ds == 4)
								extracted[f] = ir.ConstF32(0.0f);
							else if (ds == 5)
								extracted[f] = ir.ConstF32(1.0f);
							else
								return Reject("tex_bad_dstsel");
						}
						for (int f = 0; f < 4; f++)
						{
							if (extracted[f] != kInvalidSsa)
								WriteGpr(static_cast<uint32_t>(t.dstGpr), static_cast<uint32_t>(f), extracted[f]);
						}
					}
					else
					{
						return Reject("unsupported_tex_op");
					}
				}
				return true;
			}

			SsaId ReadExportComp(const LatteDecompilerCFInstruction& cf, uint32_t burstIdx, uint32_t compIdx)
			{
				uint8_t sel = cf.exportComponentSel[compIdx];
				if (sel < 4)
					return ir.AsF32(ReadGpr(cf.exportSourceGPR + burstIdx, sel));
				if (sel == 4 || sel == 7)
					return ir.ConstF32(0.0f);
				if (sel == 5)
					return ir.ConstF32(1.0f);
				return ir.ConstF32(0.0f);
			}

			bool EmitExport(const LatteDecompilerCFInstruction& cf)
			{
				if (isVS)
				{
					if (cf.exportType == 1 && cf.exportArrayBase == GPU7_DECOMPILER_CF_EXPORT_BASE_POSITION)
					{
						SsaId px = ReadExportComp(cf, 0, 0);
						SsaId py = ReadExportComp(cf, 0, 1);
						SsaId pz = ReadExportComp(cf, 0, 2);
						SsaId pw = ReadExportComp(cf, 0, 3);
						SsaId wsX = LoadUfScalar(UfMemberKind::WindowSpaceTransform, 0);
						SsaId wsY = LoadUfScalar(UfMemberKind::WindowSpaceTransform, 1);
						SsaId wsZ = LoadUfScalar(UfMemberKind::WindowSpaceTransform, 2);
						SsaId wsW = LoadUfScalar(UfMemberKind::WindowSpaceTransform, 3);
						px = ir.EmitBinary(IrOp::FAdd, ValType::F32, ir.EmitBinary(IrOp::FMul, ValType::F32, px, wsX), wsZ);
						py = ir.EmitBinary(IrOp::FAdd, ValType::F32, ir.EmitBinary(IrOp::FMul, ValType::F32, py, wsY), wsW);
						SsaId zScale = LoadUfScalar(UfMemberKind::ZTransform, 0);
						SsaId zBias = LoadUfScalar(UfMemberKind::ZTransform, 1);
						pz = ir.EmitBinary(IrOp::FMul, ValType::F32,
							ir.EmitBinary(IrOp::FAdd, ValType::F32, pz, ir.EmitBinary(IrOp::FMul, ValType::F32, pw, zBias)),
							zScale);

						IrInst sp{}; sp.op = IrOp::StorePosition; sp.numArgs = 4;
						sp.args[0] = px; sp.args[1] = py; sp.args[2] = pz; sp.args[3] = pw;
						ir.EmitRaw(sp);
						return true;
					}
					if (cf.exportType == 1 && cf.exportArrayBase == GPU7_DECOMPILER_CF_EXPORT_POINT_SIZE)
					{
						if (ctx->analyzer.outputPointSize)
						{
							IrInst sp{}; sp.op = IrOp::StorePointSize; sp.numArgs = 1;
							sp.args[0] = ReadExportComp(cf, 0, 0);
							ir.EmitRaw(sp);
						}
						return true;
					}
					if (cf.exportType == 2 && cf.exportArrayBase < 32)
					{
						for (uint32_t b = 0; b < cf.exportBurstCount + 1; b++)
						{
							uint32_t paramIdx = cf.exportArrayBase + b;
							if (paramIdx >= 32) break;
							uint32_t semId = (ctx->contextRegisters[mmSPI_VS_OUT_ID_0 + (paramIdx / 4)] >> (8 * (paramIdx % 4))) & 0xFF;
							if (semId == 0xFF || semId > LATTE_ANALYZER_IMPORT_INDEX_PARAM_MAX || vsSemToSlot[semId] < 0)
								continue;
							uint32_t slot = static_cast<uint32_t>(vsSemToSlot[semId]);
							for (uint32_t c = 0; c < 4; c++)
							{
								if (cf.exportComponentSel[c] == 7)
									continue;
								IrInst sv{}; sv.op = IrOp::StoreVsVarying; sv.imm0 = slot; sv.imm1 = c; sv.numArgs = 1;
								sv.args[0] = ReadExportComp(cf, b, c);
								ir.EmitRaw(sv);
							}
						}
						return true;
					}
					return Reject("vs_unsupported_export");
				}
				else if (isPS)
				{
					if (cf.exportType == 0 && cf.exportArrayBase < 8)
					{
						for (uint32_t b = 0; b < cf.exportBurstCount + 1; b++)
						{
							sint32 colorIdx = LatteDecompiler_getColorOutputIndexFromExportIndex(ctx, cf.exportArrayBase + b);
							SsaId r = ReadExportComp(cf, b, 0);
							SsaId g = ReadExportComp(cf, b, 1);
							SsaId bl = ReadExportComp(cf, b, 2);
							SsaId a = ReadExportComp(cf, b, 3);

							if (colorIdx == 0 && ctx->options->statelessDynamicAlphaTest)
							{
								SsaId ref = LoadUfScalar(UfMemberKind::AlphaTestRef, 0);
								SsaId fn = LoadUfScalar(UfMemberKind::AlphaTestFunc, 0);
								SsaId lt = ir.EmitBinary(IrOp::FOLt, ValType::Bool, a, ref);
								SsaId eq = ir.EmitBinary(IrOp::FOEq, ValType::Bool, a, ref);
								SsaId gt = ir.EmitBinary(IrOp::FOGt, ValType::Bool, a, ref);
								SsaId aBit = ir.EmitSelect(lt, ir.ConstU32(1),
									ir.EmitSelect(eq, ir.ConstU32(2),
										ir.EmitSelect(gt, ir.ConstU32(4), ir.ConstU32(8))));
								SsaId is5or7 = ir.EmitBinary(IrOp::LogOr, ValType::Bool,
									ir.EmitBinary(IrOp::IEq, ValType::Bool, fn, ir.ConstU32(5)),
									ir.EmitBinary(IrOp::IEq, ValType::Bool, fn, ir.ConstU32(7)));
								SsaId aMask = ir.EmitBinary(IrOp::BitOr, ValType::U32, fn,
									ir.EmitSelect(is5or7, ir.ConstU32(8), ir.ConstU32(0)));
								SsaId fail = ir.EmitBinary(IrOp::IEq, ValType::Bool,
									ir.EmitBinary(IrOp::BitAnd, ValType::U32, aBit, aMask), ir.ConstU32(0));
								IrInst d{}; d.op = IrOp::DiscardIf; d.numArgs = 1; d.args[0] = fail;
								ir.EmitRaw(d);
							}

							if (colorIdx >= 0 && colorIdx < 8 && (shader->pixelColorOutputMask & (1u << colorIdx)) != 0)
							{
								IrInst sc{}; sc.op = IrOp::StorePixelColor; sc.imm0 = static_cast<uint32_t>(colorIdx); sc.numArgs = 4;
								sc.args[0] = r; sc.args[1] = g; sc.args[2] = bl; sc.args[3] = a;
								ir.EmitRaw(sc);
							}
						}
						return true;
					}
					if (cf.exportType == 0 && cf.exportArrayBase == 61)
					{
						if (cf.exportBurstCount > 0 || cf.exportComponentSel[0] == 7 || cf.exportComponentSel[1] != 7)
							return Reject("ps_unsupported_depth_export");
						writesDepth = true;
						IrInst sd{}; sd.op = IrOp::StoreFragDepth; sd.numArgs = 1;
						sd.args[0] = ReadExportComp(cf, 0, 0);
						ir.EmitRaw(sd);
						return true;
					}
					return Reject("ps_unsupported_export");
				}
				return Reject("bad_stage_export");
			}

			bool EmitStreamWrite(const LatteDecompilerCFInstruction& cf)
			{
				if (!ctx->analyzer.hasStreamoutEnable)
					return true;
				uint32_t bufIdx = (cf.type == GPU7_CF_INST_MEM_STREAM0_WRITE) ? 0u : 1u;
				if (!isVS || sbBaseSsa[bufIdx] == kInvalidSsa)
					return Reject("streamout_bad_base");

				SsaId en = ir.EmitBinary(IrOp::INe, ValType::Bool, LoadUfScalar(UfMemberKind::StreamoutEnable, 0), ir.ConstU32(0));
				EmitIf(en);

				uint32_t arrSize = cf.memWriteArraySize + 1;
				for (uint32_t i = 0; i < arrSize && i < 4; i++)
				{
					if ((cf.memWriteCompMask & (1u << i)) == 0)
						continue;
					SsaId idx = ir.EmitBinary(IrOp::IAdd, ValType::I32, sbBaseSsa[bufIdx], ir.ConstI32(static_cast<int32_t>(cf.exportArrayBase + i)));
					SsaId val = ir.AsI32(ReadGpr(cf.exportSourceGPR, i));
					IrInst sw{}; sw.op = IrOp::StoreStreamout; sw.numArgs = 2; sw.args[0] = idx; sw.args[1] = val;
					ir.EmitRaw(sw);
				}

				EmitEndIf();
				return true;
			}

			bool LowerCFInstructions()
			{
				bool modActive = ctx->analyzer.modifiesPixelActiveState;
				activeMaskAlwaysTrueAtTop = true;

				for (const auto& cf : ctx->cfInstructions)
				{
					if (cf.type == GPU7_CF_INST_ALU || cf.type == GPU7_CF_INST_ALU_PUSH_BEFORE ||
						cf.type == GPU7_CF_INST_ALU_POP_AFTER || cf.type == GPU7_CF_INST_ALU_POP2_AFTER ||
						cf.type == GPU7_CF_INST_ALU_BREAK || cf.type == GPU7_CF_INST_ALU_ELSE_AFTER)
					{
						if (cf.type != GPU7_CF_INST_ALU)
							activeMaskAlwaysTrueAtTop = false;

						bool emitGuard = NeedsCfGuard(cf, activeMaskAlwaysTrueAtTop);
						if (emitGuard)
						{
							int cIdx = (cf.type == GPU7_CF_INST_ALU_PUSH_BEFORE) ? cf.activeStackDepth : (cf.activeStackDepth + 1);
							SsaId cond = ir.EmitVarLoad(activeStackCVar[cIdx]);
							EmitIf(cond);
						}

						if (cf.type == GPU7_CF_INST_ALU_PUSH_BEFORE)
						{
							int d = cf.activeStackDepth;
							if (depth0AlwaysActive && d == 1)
							{
								ir.EmitVarStore(activeStackVar[1], ir.ConstBool(true));
								ir.EmitVarStore(activeStackCVar[2], ir.ConstBool(true));
							}
							else
							{
								ir.EmitVarStore(activeStackVar[d], ir.EmitVarLoad(activeStackVar[d - 1]));
								ir.EmitVarStore(activeStackCVar[d + 1], ir.EmitVarLoad(activeStackCVar[d]));
							}
						}

						if (cf.type == GPU7_CF_INST_ALU_BREAK)
						{
							if (aluBreakVar == 0xFFFFFFFFu)
								aluBreakVar = ir.AllocLocalVar(ValType::Bool, 0u);
							ir.EmitVarStore(aluBreakVar, ir.ConstBool(false));
						}

						if (!EmitAluClause(cf))
							return false;

						if (cf.type == GPU7_CF_INST_ALU_BREAK)
						{
							IrInst brk{}; brk.op = IrOp::LoopBreakIf; brk.numArgs = 1; brk.args[0] = ir.EmitVarLoad(aluBreakVar);
							ir.EmitRaw(brk);
						}

						if (cf.type == GPU7_CF_INST_ALU_PUSH_BEFORE)
						{
							if (emitGuard)
							{
								EmitElse();
								int d = cf.activeStackDepth;
								ir.EmitVarStore(activeStackVar[d], ir.ConstBool(false));
								ir.EmitVarStore(activeStackCVar[d + 1], ir.ConstBool(false));
								EmitEndIf();
							}
						}
						else if (emitGuard)
						{
							EmitEndIf();
						}

						if (cf.type == GPU7_CF_INST_ALU_POP_AFTER)
						{
							int d = cf.activeStackDepth - 1;
							if (!(depth0AlwaysActive && d == 0))
							{
								SsaId v = (depth0AlwaysActive && d == 1)
									? ir.EmitVarLoad(activeStackVar[1])
									: ir.EmitBinary(IrOp::LogAnd, ValType::Bool, ir.EmitVarLoad(activeStackVar[d]), ir.EmitVarLoad(activeStackCVar[d]));
								ir.EmitVarStore(activeStackCVar[d + 1], v);
							}
						}
						else if (cf.type == GPU7_CF_INST_ALU_POP2_AFTER)
						{
							int d = cf.activeStackDepth - 2;
							if (!(depth0AlwaysActive && d == 0))
							{
								SsaId v = (depth0AlwaysActive && d == 1)
									? ir.EmitVarLoad(activeStackVar[1])
									: ir.EmitBinary(IrOp::LogAnd, ValType::Bool, ir.EmitVarLoad(activeStackVar[d]), ir.EmitVarLoad(activeStackCVar[d]));
								ir.EmitVarStore(activeStackCVar[d + 1], v);
							}
						}
						else if (cf.type == GPU7_CF_INST_ALU_ELSE_AFTER)
						{
							if (cf.popCount != 0)
								return Reject("else_after_popcount");
							int d = cf.activeStackDepth;
							SsaId flipped = ir.EmitUnary(IrOp::LogNot, ValType::Bool, ir.EmitVarLoad(activeStackVar[d]));
							ir.EmitVarStore(activeStackVar[d], flipped);
							SsaId c = (depth0AlwaysActive && d == 1)
								? flipped
								: ir.EmitBinary(IrOp::LogAnd, ValType::Bool, flipped, ir.EmitVarLoad(activeStackCVar[d]));
							ir.EmitVarStore(activeStackCVar[d + 1], c);
						}
					}
					else if (cf.type == GPU7_CF_INST_TEX)
					{
						bool emitGuard = NeedsCfGuard(cf, activeMaskAlwaysTrueAtTop);
						if (emitGuard)
						{
							SsaId cond = ir.EmitVarLoad(activeStackCVar[cf.activeStackDepth + 1]);
							EmitIf(cond);
						}
						if (!EmitTexClause(cf))
							return false;
						if (emitGuard)
						{
							EmitEndIf();
						}
					}
					else if (cf.type == GPU7_CF_INST_EXPORT || cf.type == GPU7_CF_INST_EXPORT_DONE)
					{
						if (!EmitExport(cf))
							return false;
					}
					else if (cf.type == GPU7_CF_INST_ELSE)
					{
						activeMaskAlwaysTrueAtTop = false;
						int d = cf.activeStackDepth;
						SsaId flipped = ir.EmitUnary(IrOp::LogNot, ValType::Bool, ir.EmitVarLoad(activeStackVar[d]));
						ir.EmitVarStore(activeStackVar[d], flipped);
						SsaId c = (depth0AlwaysActive && d == 1)
							? flipped
							: ir.EmitBinary(IrOp::LogAnd, ValType::Bool, flipped, ir.EmitVarLoad(activeStackCVar[d]));
						ir.EmitVarStore(activeStackCVar[d + 1], c);
					}
					else if (cf.type == GPU7_CF_INST_POP)
					{
						int d = cf.activeStackDepth - static_cast<int>(cf.popCount);
						if (!(depth0AlwaysActive && d == 0))
						{
							SsaId v = (depth0AlwaysActive && d == 1)
								? ir.EmitVarLoad(activeStackVar[1])
								: ir.EmitBinary(IrOp::LogAnd, ValType::Bool, ir.EmitVarLoad(activeStackVar[d]), ir.EmitVarLoad(activeStackCVar[d]));
							ir.EmitVarStore(activeStackCVar[d + 1], v);
						}
					}
					else if (cf.type == GPU7_CF_INST_LOOP_START_DX10 || cf.type == GPU7_CF_INST_LOOP_START_NO_AL)
					{
						activeMaskAlwaysTrueAtTop = false;
						uint32_t savedVar = ir.AllocLocalVar(ValType::Bool, 0u);
						ir.EmitVarStore(savedVar, ir.EmitVarLoad(activeStackCVar[cf.activeStackDepth + 1]));
						loopActiveVars.push_back(savedVar);

						uint32_t cntVar = ir.AllocLocalVar(ValType::I32, 0u);
						ir.EmitVarStore(cntVar, ir.ConstI32(0));
						loopCounterVars.push_back(cntVar);

						EmitLoopBegin();

						SsaId active = ir.EmitVarLoad(activeStackCVar[cf.activeStackDepth + 1]);
						SsaId cnt = ir.EmitVarLoad(cntVar);
						SsaId underLim = ir.EmitBinary(IrOp::SLt, ValType::Bool, cnt, ir.ConstI32(500));
						SsaId keepGoing = ir.EmitBinary(IrOp::LogAnd, ValType::Bool, active, underLim);
						IrInst brk{}; brk.op = IrOp::LoopBreakIf; brk.numArgs = 1; brk.args[0] = ir.EmitUnary(IrOp::LogNot, ValType::Bool, keepGoing);
						ir.EmitRaw(brk);
						ir.EmitVarStore(cntVar, ir.EmitBinary(IrOp::IAdd, ValType::I32, cnt, ir.ConstI32(1)));
					}
					else if (cf.type == GPU7_CF_INST_LOOP_END)
					{
						if (loopActiveVars.empty())
							return Reject("unmatched_loop_end");
						uint32_t savedVar = loopActiveVars.back();
						loopActiveVars.pop_back();
						loopCounterVars.pop_back();

						EmitLoopEnd();

						if (!(depth0AlwaysActive && cf.activeStackDepth == 0))
							ir.EmitVarStore(activeStackCVar[cf.activeStackDepth + 1], ir.EmitVarLoad(savedVar));
					}
					else if (cf.type == GPU7_CF_INST_LOOP_BREAK)
					{
						if (modActive)
						{
							IrInst brk{}; brk.op = IrOp::LoopBreakIf; brk.numArgs = 1;
							brk.args[0] = ir.EmitVarLoad(activeStackCVar[cf.activeStackDepth + 1]);
							ir.EmitRaw(brk);
						}
						else
						{
							IrInst brk{}; brk.op = IrOp::LoopBreakIf; brk.numArgs = 1; brk.args[0] = ir.ConstBool(true);
							ir.EmitRaw(brk);
						}
					}
					else if (cf.type == GPU7_CF_INST_MEM_STREAM0_WRITE || cf.type == GPU7_CF_INST_MEM_STREAM1_WRITE)
					{
						if (!EmitStreamWrite(cf))
							return false;
					}
					else
					{
						return Reject("unsupported_cf");
					}
				}

				// VS default point size if outputPointSize && !writesPointSize
				if (isVS && ctx->analyzer.outputPointSize && !ctx->analyzer.writesPointSize)
				{
					IrInst sp{}; sp.op = IrOp::StorePointSize; sp.numArgs = 1;
					sp.args[0] = LoadUfScalar(UfMemberKind::PointSize, 0);
					ir.EmitRaw(sp);
				}

				return true;
			}

			// Emit optimized Scalar SSA IR to SPIR-V 1.3 binary
			std::vector<uint32_t> EmitSpirv(TranslateStats* outStats)
			{
				SpirvBuilder spv;
				spv.SetExecutionModel(isVS ? spv::ExecutionModelVertex : spv::ExecutionModelFragment);
				if (isPS)
				{
					spv.AddExecutionMode(spv::ExecutionModeOriginUpperLeft);
					if (writesDepth)
						spv.AddExecutionMode(spv::ExecutionModeDepthReplacing);
				}
				if (ctx->options->spirvInstrinsics.hasRoundingModeRTEFloat32)
				{
					spv.AddCapability(spv::CapabilityRoundingModeRTE);
					spv.AddExtension("SPV_KHR_float_controls");
					spv.AddExecutionModeLiteral(spv::ExecutionModeRoundingModeRTE, 32);
				}

				auto spvType = [&](ValType t) -> SpvId {
					switch (t)
					{
					case ValType::F32: return spv.TypeF32();
					case ValType::I32: return spv.TypeI32();
					case ValType::U32: return spv.TypeU32();
					case ValType::Bool: return spv.TypeBool();
					default: return spv.TypeVoid();
					}
				};

				SpvId tF32 = spv.TypeF32();
				SpvId tI32 = spv.TypeI32();
				SpvId tU32 = spv.TypeU32();
				SpvId tBool = spv.TypeBool();
				SpvId tVec2 = spv.TypeVec(tF32, 2);
				SpvId tVec3 = spv.TypeVec(tF32, 3);
				SpvId tVec4 = spv.TypeVec(tF32, 4);
				SpvId tIVec4 = spv.TypeVec(tI32, 4);
				SpvId tUVec4 = spv.TypeVec(tU32, 4);

				const auto& rm = ctx->output->resourceMappingVK;

				// 1. Uniform block (ufBlock)
				SpvId ufBlockVar = 0;
				if (ctx->hasUniformVarBlock && ufBlockMemberCount > 0)
				{
					std::vector<SpvId> memberTypes(ufBlockMemberCount, 0);
					for (size_t k = 0; k < ufMembers.size(); k++)
					{
						const auto& m = ufMembers[k];
						if (m.memberIndex < 0) continue;
						SpvId elemT = spvType(m.scalarType);
						if (m.vecWidth > 1)
							elemT = spv.TypeVec(elemT, m.vecWidth);
						if (m.arrayCount > 0)
							elemT = spv.TypeArray(elemT, m.arrayCount, 16);
						memberTypes[m.memberIndex] = elemT;
					}
					SpvId st = spv.TypeStruct(memberTypes);
					spv.Decorate(st, spv::DecorationBlock);
					for (size_t k = 0; k < ufMembers.size(); k++)
					{
						const auto& m = ufMembers[k];
						if (m.memberIndex >= 0)
							spv.MemberDecorateLiteral(st, static_cast<uint32_t>(m.memberIndex), spv::DecorationOffset, m.byteOffset);
					}
					ufBlockVar = spv.AddGlobalVariable(st, spv::StorageClassUniform, false);
					spv.DecorateLiteral(ufBlockVar, spv::DecorationDescriptorSet, rm.setIndex);
					spv.DecorateLiteral(ufBlockVar, spv::DecorationBinding, static_cast<uint32_t>(rm.uniformVarsBufferBindingPoint));
				}

				// 2. Constant buffers (FULL_CBANK)
				std::array<SpvId, LATTE_NUM_MAX_UNIFORM_BUFFERS> cbankVars{};
				if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
				{
					for (uint32_t i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
					{
						if (cbankSizes[i] == 0) continue;
						SpvId arrT = spv.TypeArray(tVec4, cbankSizes[i], 16);
						SpvId st = spv.TypeStruct({ arrT });
						spv.Decorate(st, spv::DecorationBlock);
						spv.MemberDecorateLiteral(st, 0, spv::DecorationOffset, 0);
						SpvId var = spv.AddGlobalVariable(st, spv::StorageClassUniform, false);
						spv.DecorateLiteral(var, spv::DecorationDescriptorSet, rm.setIndex);
						spv.DecorateLiteral(var, spv::DecorationBinding, static_cast<uint32_t>(rm.uniformBuffersBindingPoint[i]));
						cbankVars[i] = var;
					}
				}

				// 3. Textures (sampled images)
				std::array<SpvId, LATTE_NUM_MAX_TEX_UNITS> texVars{};
				std::array<SpvId, LATTE_NUM_MAX_TEX_UNITS> texSampledTypes{};
				std::array<SpvId, LATTE_NUM_MAX_TEX_UNITS> texImgTypes{};
				for (int i = 0; i < LATTE_NUM_MAX_TEX_UNITS; i++)
				{
					if (!ctx->output->textureUnitMask[i]) continue;
					auto dim = shader->textureUnitDim[i];
					spv::Dim sdim = spv::Dim2D;
					uint32_t arrayed = 0;
					if (dim == Latte::E_DIM::DIM_1D) sdim = spv::Dim1D;
					else if (dim == Latte::E_DIM::DIM_2D || dim == Latte::E_DIM::DIM_2D_MSAA) sdim = spv::Dim2D;
					else if (dim == Latte::E_DIM::DIM_2D_ARRAY) { sdim = spv::Dim2D; arrayed = 1; }
					else if (dim == Latte::E_DIM::DIM_3D) sdim = spv::Dim3D;
					else if (dim == Latte::E_DIM::DIM_CUBEMAP) { sdim = spv::DimCube; arrayed = 1; spv.AddCapability(spv::CapabilitySampledCubeArray); }

					SpvId imgT = spv.TypeImage(tF32, sdim, 0, arrayed, 0, 1);
					SpvId siT = spv.TypeSampledImage(imgT);
					SpvId var = spv.AddGlobalVariable(siT, spv::StorageClassUniformConstant, false);
					spv.DecorateLiteral(var, spv::DecorationDescriptorSet, rm.setIndex);
					spv.DecorateLiteral(var, spv::DecorationBinding, static_cast<uint32_t>(rm.textureUnitToBindingPoint[i]));
					texImgTypes[i] = imgT;
					texSampledTypes[i] = siT;
					texVars[i] = var;
				}

				// 4. Streamout SSBO
				SpvId streamoutVar = 0;
				if (isVS && ctx->analyzer.hasStreamoutEnable && ctx->analyzer.useSSBOForStreamout && ctx->analyzer.hasStreamoutWrite)
				{
					SpvId rtArr = spv.TypeRuntimeArray(tI32, 4);
					SpvId st = spv.TypeStruct({ rtArr });
					spv.Decorate(st, spv::DecorationBlock);
					spv.MemberDecorateLiteral(st, 0, spv::DecorationOffset, 0);
					streamoutVar = spv.AddGlobalVariable(st, spv::StorageClassStorageBuffer, false);
					spv.DecorateLiteral(streamoutVar, spv::DecorationDescriptorSet, rm.setIndex);
					spv.DecorateLiteral(streamoutVar, spv::DecorationBinding, static_cast<uint32_t>(rm.tfStorageBindingPoint));
				}

				// 5. Builtin & Location Inputs/Outputs
				SpvId varVertexId = 0, varInstanceId = 0, varFragCoord = 0, varPointCoord = 0, varFrontFacing = 0;
				SpvId varPerVertex = 0, varFragDepth = 0;
				std::vector<SpvId> attrVars;
				std::vector<SpvId> vsOutVars;
				std::vector<SpvId> psInVars;
				std::array<SpvId, 8> psOutVars{};

				if (isVS)
				{
					if (usesVertexId)
					{
						varVertexId = spv.AddGlobalVariable(tI32, spv::StorageClassInput, true);
						spv.DecorateLiteral(varVertexId, spv::DecorationBuiltIn, spv::BuiltInVertexIndex);
					}
					if (usesInstanceId)
					{
						varInstanceId = spv.AddGlobalVariable(tI32, spv::StorageClassInput, true);
						spv.DecorateLiteral(varInstanceId, spv::DecorationBuiltIn, spv::BuiltInInstanceIndex);
					}
					attrVars.resize(shader->statelessAttrCount, 0);
					for (uint32_t k = 0; k < shader->statelessAttrCount; k++)
					{
						uint32_t semId = shader->statelessAttrSemantics[k];
						SpvId var = spv.AddGlobalVariable(tUVec4, spv::StorageClassInput, true);
						spv.DecorateLiteral(var, spv::DecorationLocation, static_cast<uint32_t>(rm.attributeMapping[semId]));
						attrVars[k] = var;
					}

					// gl_PerVertex output block
					std::vector<SpvId> pvMembers = { tVec4 };
					if (ctx->analyzer.outputPointSize)
						pvMembers.push_back(tF32);
					SpvId pvStruct = spv.TypeStruct(pvMembers);
					spv.Decorate(pvStruct, spv::DecorationBlock);
					spv.MemberDecorateLiteral(pvStruct, 0, spv::DecorationBuiltIn, spv::BuiltInPosition);
					if (ctx->analyzer.outputPointSize)
						spv.MemberDecorateLiteral(pvStruct, 1, spv::DecorationBuiltIn, spv::BuiltInPointSize);
					varPerVertex = spv.AddGlobalVariable(pvStruct, spv::StorageClassOutput, true);

					vsOutVars.resize(vsOutputs.size(), 0);
					for (size_t i = 0; i < vsOutputs.size(); i++)
					{
						SpvId var = spv.AddGlobalVariable(tVec4, spv::StorageClassOutput, true);
						spv.DecorateLiteral(var, spv::DecorationLocation, vsOutputs[i].location);
						vsOutVars[i] = var;
					}
				}
				else if (isPS)
				{
					if (ctx->analyzer.hasFragCoordAccess)
					{
						varFragCoord = spv.AddGlobalVariable(tVec4, spv::StorageClassInput, true);
						spv.DecorateLiteral(varFragCoord, spv::DecorationBuiltIn, spv::BuiltInFragCoord);
					}
					if (usesPointCoord)
					{
						varPointCoord = spv.AddGlobalVariable(tVec2, spv::StorageClassInput, true);
						spv.DecorateLiteral(varPointCoord, spv::DecorationBuiltIn, spv::BuiltInPointCoord);
					}
					if (usesFrontFacing)
					{
						varFrontFacing = spv.AddGlobalVariable(tBool, spv::StorageClassInput, true);
						spv.DecorateLiteral(varFrontFacing, spv::DecorationBuiltIn, spv::BuiltInFrontFacing);
					}
					psInVars.resize(psInputs.size(), 0);
					for (size_t i = 0; i < psInputs.size(); i++)
					{
						SpvId var = spv.AddGlobalVariable(tVec4, spv::StorageClassInput, true);
						spv.DecorateLiteral(var, spv::DecorationLocation, psInputs[i].location);
						if (psInputs[i].isFlat)
							spv.Decorate(var, spv::DecorationFlat);
						if (psInputs[i].isNoPerspective)
							spv.Decorate(var, spv::DecorationNoPerspective);
						psInVars[i] = var;
					}
					for (uint32_t i = 0; i < 8; i++)
					{
						if ((shader->pixelColorOutputMask & (1u << i)) != 0)
						{
							SpvId var = spv.AddGlobalVariable(tVec4, spv::StorageClassOutput, true);
							spv.DecorateLiteral(var, spv::DecorationLocation, i);
							psOutVars[i] = var;
						}
					}
					if (writesDepth)
					{
						varFragDepth = spv.AddGlobalVariable(tF32, spv::StorageClassOutput, true);
						spv.DecorateLiteral(varFragDepth, spv::DecorationBuiltIn, spv::BuiltInFragDepth);
					}
				}

				// 6. Local variables (only live ones!)
				const auto& lvars = ir.LocalVars();
				std::vector<SpvId> spvLocalVars(lvars.size(), 0);
				uint32_t liveLocalCount = 0;
				for (size_t i = 0; i < lvars.size(); i++)
				{
					if (!lvars[i].used) continue;
					liveLocalCount++;
					SpvId initConst = 0;
					if (lvars[i].type == ValType::F32) initConst = spv.ConstF32Bits(lvars[i].initBits);
					else if (lvars[i].type == ValType::I32) initConst = spv.ConstI32(static_cast<int32_t>(lvars[i].initBits));
					else if (lvars[i].type == ValType::U32) initConst = spv.ConstU32(lvars[i].initBits);
					else if (lvars[i].type == ValType::Bool) initConst = spv.ConstBool(lvars[i].initBits != 0);
					spvLocalVars[i] = spv.AddLocalVariable(spvType(lvars[i].type), initConst);
				}

				// 7. Emit main() body
				SpvId attrArrVar = 0, attrLoopIdxVar = 0;
				const uint32_t numAttrs = isVS ? shader->statelessAttrCount : 0u;
				if (numAttrs >= 2)
				{
					SpvId tAttrArr = spv.TypeArray(tUVec4, numAttrs, 0);
					attrArrVar = spv.AddLocalVariable(tAttrArr);
					attrLoopIdxVar = spv.AddLocalVariable(tU32, spv.ConstU32(0u));
				}

				spv.BeginMainFunction();

				// Vectorized single-loop stateless vertex attribute decode (emitted once per VS!)
				std::vector<SpvId> decodedAttrVec(numAttrs, 0);
				if (numAttrs > 0)
				{
					SpvId tBVec4 = spv.TypeVec(tBool, 4);
					SpvId u0 = spv.ConstU32(0u), u1 = spv.ConstU32(1u), u2 = spv.ConstU32(2u), u3 = spv.ConstU32(3u);
					SpvId u4 = spv.ConstU32(4u), u5 = spv.ConstU32(5u), u6 = spv.ConstU32(6u), u7 = spv.ConstU32(7u);
					SpvId u8 = spv.ConstU32(8u), u16 = spv.ConstU32(16u);
					SpvId uvec0 = spv.ConstComposite(tUVec4, { u0, u0, u0, u0 });
					SpvId uvec8 = spv.ConstComposite(tUVec4, { u8, u8, u8, u8 });
					SpvId uvec24 = spv.ConstComposite(tUVec4, { spv.ConstU32(24u), spv.ConstU32(24u), spv.ConstU32(24u), spv.ConstU32(24u) });
					SpvId uvecFF = spv.ConstComposite(tUVec4, { spv.ConstU32(0xFFu), spv.ConstU32(0xFFu), spv.ConstU32(0xFFu), spv.ConstU32(0xFFu) });
					SpvId uvecFF00 = spv.ConstComposite(tUVec4, { spv.ConstU32(0xFF00u), spv.ConstU32(0xFF00u), spv.ConstU32(0xFF00u), spv.ConstU32(0xFF00u) });
					SpvId uvecFF0000 = spv.ConstComposite(tUVec4, { spv.ConstU32(0xFF0000u), spv.ConstU32(0xFF0000u), spv.ConstU32(0xFF0000u), spv.ConstU32(0xFF0000u) });
					SpvId uvecP10Sh = spv.ConstComposite(tUVec4, { u0, spv.ConstU32(10u), spv.ConstU32(20u), spv.ConstU32(30u) });
					SpvId uvecP10Mk = spv.ConstComposite(tUVec4, { spv.ConstU32(0x3FFu), spv.ConstU32(0x3FFu), spv.ConstU32(0x3FFu), u3 });
					SpvId uvecVmBits = spv.ConstComposite(tUVec4, { u1, u2, u4, u8 });
					SpvId fvecNeg1 = spv.ConstComposite(tVec4, { spv.ConstF32(-1.0f), spv.ConstF32(-1.0f), spv.ConstF32(-1.0f), spv.ConstF32(-1.0f) });
					SpvId fvec511 = spv.ConstComposite(tVec4, { spv.ConstF32(511.0f), spv.ConstF32(511.0f), spv.ConstF32(511.0f), spv.ConstF32(511.0f) });
					SpvId fvec1023 = spv.ConstComposite(tVec4, { spv.ConstF32(1023.0f), spv.ConstF32(1023.0f), spv.ConstF32(1023.0f), spv.ConstF32(1023.0f) });

					auto splatB = [&](SpvId b) { return spv.EmitOpRes(spv::OpCompositeConstruct, tBVec4, { b, b, b, b }); };
					auto splatU = [&](SpvId u) { return spv.EmitOpRes(spv::OpCompositeConstruct, tUVec4, { u, u, u, u }); };
					auto splatF = [&](SpvId f) { return spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { f, f, f, f }); };

					auto emitDecodeVec4 = [&](SpvId raw, SpvId flags) -> SpvId {
						SpvId endian = spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { flags, u3 });
						SpvId mode = spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { flags, u2 }), u7 });
						SpvId isSigned = spv.EmitOpRes(spv::OpINotEqual, tBool, { spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { flags, u5 }), u1 }), u0 });
						SpvId is16bit = spv.EmitOpRes(spv::OpINotEqual, tBool, { spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { flags, u6 }), u1 }), u0 });
						SpvId isScaled = spv.EmitOpRes(spv::OpINotEqual, tBool, { spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { flags, u7 }), u1 }), u0 });
						SpvId isIntOne = spv.EmitOpRes(spv::OpINotEqual, tBool, { spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { flags, u8 }), u1 }), u0 });
						SpvId oneVal = spv.EmitOpRes(spv::OpSelect, tU32, { isIntOne, u1, spv.ConstU32(0x3f800000u) });
						SpvId validMask = spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { flags, spv.ConstU32(9u) }), spv.ConstU32(0xFu) });

						// Endian swap (vectorized uvec4)
						SpvId v16 = spv.EmitOpRes(spv::OpBitwiseOr, tUVec4, {
							spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4, { spv.EmitOpRes(spv::OpShiftRightLogical, tUVec4, { raw, uvec8 }), uvecFF }),
							spv.EmitOpRes(spv::OpShiftLeftLogical, tUVec4, { spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4, { raw, uvecFF }), uvec8 })
						});
						SpvId v32 = spv.EmitOpRes(spv::OpBitwiseOr, tUVec4, {
							spv.EmitOpRes(spv::OpBitwiseOr, tUVec4, {
								spv.EmitOpRes(spv::OpShiftRightLogical, tUVec4, { raw, uvec24 }),
								spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4, { spv.EmitOpRes(spv::OpShiftRightLogical, tUVec4, { raw, uvec8 }), uvecFF00 })
							}),
							spv.EmitOpRes(spv::OpBitwiseOr, tUVec4, {
								spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4, { spv.EmitOpRes(spv::OpShiftLeftLogical, tUVec4, { raw, uvec8 }), uvecFF0000 }),
								spv.EmitOpRes(spv::OpShiftLeftLogical, tUVec4, { raw, uvec24 })
							})
						});
						SpvId vWzyx = spv.EmitOpRes(spv::OpVectorShuffle, tUVec4, { raw, raw, 3u, 2u, 1u, 0u });
						SpvId e0 = splatB(spv.EmitOpRes(spv::OpIEqual, tBool, { endian, u0 }));
						SpvId e1 = splatB(spv.EmitOpRes(spv::OpIEqual, tBool, { endian, u1 }));
						SpvId e2 = splatB(spv.EmitOpRes(spv::OpIEqual, tBool, { endian, u2 }));
						SpvId v = spv.EmitOpRes(spv::OpSelect, tUVec4, { e0, raw,
							spv.EmitOpRes(spv::OpSelect, tUVec4, { e1, v16,
								spv.EmitOpRes(spv::OpSelect, tUVec4, { e2, v32, vWzyx }) }) });

						// mode == 1: half-float unpack
						SpvId vx = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { v, 0u });
						SpvId vy = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { v, 1u });
						SpvId vz = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { v, 2u });
						SpvId vw = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { v, 3u });
						SpvId pack01 = spv.EmitOpRes(spv::OpBitwiseOr, tU32, { vx, spv.EmitOpRes(spv::OpShiftLeftLogical, tU32, { vy, u16 }) });
						SpvId pack23 = spv.EmitOpRes(spv::OpBitwiseOr, tU32, { vz, spv.EmitOpRes(spv::OpShiftLeftLogical, tU32, { vw, u16 }) });
						SpvId h01 = spv.EmitGlslExt(tVec2, GlslStd450::UnpackHalf2x16, { pack01 });
						SpvId h23 = spv.EmitGlslExt(tVec2, GlslStd450::UnpackHalf2x16, { pack23 });
						SpvId rHalf = spv.EmitOpRes(spv::OpBitcast, tUVec4, { spv.EmitOpRes(spv::OpVectorShuffle, tVec4, { h01, h23, 0u, 1u, 2u, 3u }) });

						// mode == 6: 2_10_10_10 packed (vectorized!)
						SpvId vx4 = splatU(vx);
						SpvId p10 = spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4, { spv.EmitOpRes(spv::OpShiftRightLogical, tUVec4, { vx4, uvecP10Sh }), uvecP10Mk });
						SpvId p10s = spv.EmitOpRes(spv::OpBitFieldSExtract, tIVec4, { spv.EmitOpRes(spv::OpBitcast, tIVec4, { p10 }), u0, spv.ConstU32(10u) });
						SpvId p10sf = spv.EmitGlslExt(tVec4, GlslStd450::FMax, {
							spv.EmitOpRes(spv::OpFDiv, tVec4, { spv.EmitOpRes(spv::OpConvertSToF, tVec4, { p10s }), fvec511 }), fvecNeg1 });
						SpvId p10uf = spv.EmitOpRes(spv::OpFDiv, tVec4, { spv.EmitOpRes(spv::OpConvertUToF, tVec4, { p10 }), fvec1023 });
						SpvId p10xyz = spv.EmitOpRes(spv::OpSelect, tVec4, { splatB(isSigned), p10sf, p10uf });
						SpvId p10wU = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { p10, 3u });
						SpvId p10w = spv.EmitOpRes(spv::OpFMul, tF32, { spv.EmitOpRes(spv::OpConvertUToF, tF32, { p10wU }), spv.ConstF32(1.0f / 3.0f) });
						SpvId rP10 = spv.EmitOpRes(spv::OpBitcast, tUVec4, { spv.EmitOpRes(spv::OpCompositeInsert, tVec4, { p10w, p10xyz, 3u }) });

						// modes 2, 3, 4, 5, 7 (vectorized!)
						SpvId m0 = spv.EmitOpRes(spv::OpIEqual, tBool, { mode, u0 });
						SpvId m1 = spv.EmitOpRes(spv::OpIEqual, tBool, { mode, u1 });
						SpvId m2 = spv.EmitOpRes(spv::OpIEqual, tBool, { mode, u2 });
						SpvId m3 = spv.EmitOpRes(spv::OpIEqual, tBool, { mode, u3 });
						SpvId m4 = spv.EmitOpRes(spv::OpIEqual, tBool, { mode, u4 });
						SpvId m5 = spv.EmitOpRes(spv::OpIEqual, tBool, { mode, u5 });
						SpvId m6 = spv.EmitOpRes(spv::OpIEqual, tBool, { mode, u6 });
						SpvId m7 = spv.EmitOpRes(spv::OpIEqual, tBool, { mode, u7 });

						SpvId use16 = spv.EmitOpRes(spv::OpLogicalOr, tBool, {
							spv.EmitOpRes(spv::OpLogicalOr, tBool, { m4, m5 }),
							spv.EmitOpRes(spv::OpLogicalAnd, tBool, { m7, is16bit })
						});
						SpvId useSigned = spv.EmitOpRes(spv::OpLogicalOr, tBool, {
							spv.EmitOpRes(spv::OpLogicalOr, tBool, { m3, m5 }),
							spv.EmitOpRes(spv::OpLogicalAnd, tBool, { m7, isSigned })
						});
						SpvId useSigned4 = splatB(useSigned);
						SpvId extWidth = spv.EmitOpRes(spv::OpSelect, tU32, { use16, u16, u8 });
						SpvId isIntRaw = spv.EmitOpRes(spv::OpLogicalAnd, tBool, { m7, spv.EmitOpRes(spv::OpLogicalNot, tBool, { isScaled }) });

						SpvId divScale = spv.EmitOpRes(spv::OpSelect, tF32, { m2, spv.ConstF32(255.0f),
							spv.EmitOpRes(spv::OpSelect, tF32, { m3, spv.ConstF32(127.0f),
								spv.EmitOpRes(spv::OpSelect, tF32, { m4, spv.ConstF32(65535.0f),
									spv.EmitOpRes(spv::OpSelect, tF32, { m5, spv.ConstF32(32767.0f), spv.ConstF32(1.0f) }) }) }) });
						SpvId vI = spv.EmitOpRes(spv::OpBitcast, tIVec4, { v });
						SpvId sExt = spv.EmitOpRes(spv::OpBitFieldSExtract, tIVec4, { vI, u0, extWidth });
						SpvId iVal = spv.EmitOpRes(spv::OpSelect, tIVec4, { useSigned4, sExt, vI });
						SpvId fVal = spv.EmitOpRes(spv::OpSelect, tVec4, { useSigned4,
							spv.EmitOpRes(spv::OpConvertSToF, tVec4, { sExt }),
							spv.EmitOpRes(spv::OpConvertUToF, tVec4, { v }) });
						SpvId fNorm = spv.EmitOpRes(spv::OpSelect, tVec4, { splatB(m7), fVal,
							spv.EmitGlslExt(tVec4, GlslStd450::FMax, { spv.EmitOpRes(spv::OpFDiv, tVec4, { fVal, splatF(divScale) }), fvecNeg1 }) });
						SpvId rIntScale = spv.EmitOpRes(spv::OpSelect, tUVec4, { splatB(isIntRaw),
							spv.EmitOpRes(spv::OpBitcast, tUVec4, { iVal }),
							spv.EmitOpRes(spv::OpBitcast, tUVec4, { fNorm }) });

						SpvId d0 = spv.EmitOpRes(spv::OpSelect, tUVec4, { splatB(m0), v,
							spv.EmitOpRes(spv::OpSelect, tUVec4, { splatB(m1), rHalf,
								spv.EmitOpRes(spv::OpSelect, tUVec4, { splatB(m6), rP10, rIntScale }) }) });
						SpvId vmOk = spv.EmitOpRes(spv::OpINotEqual, tBVec4, {
							spv.EmitOpRes(spv::OpBitwiseAnd, tUVec4, { splatU(validMask), uvecVmBits }), uvec0 });
						SpvId d = spv.EmitOpRes(spv::OpSelect, tUVec4, { vmOk, d0, uvec0 });

						// Swizzle output channels via OpVectorExtractDynamic (safeSel in 0..3)
						SpvId outC[4];
						for (uint32_t c = 0; c < 4; c++)
						{
							SpvId sel = spv.EmitOpRes(spv::OpBitwiseAnd, tU32, {
								spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { flags, spv.ConstU32(13u + c * 3u) }), u7 });
							SpvId safeSel = spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { sel, u3 });
							SpvId v03 = spv.EmitOpRes(spv::OpVectorExtractDynamic, tU32, { d, safeSel });
							SpvId v45 = spv.EmitOpRes(spv::OpSelect, tU32, { spv.EmitOpRes(spv::OpIEqual, tBool, { sel, u4 }), u0, oneVal });
							outC[c] = spv.EmitOpRes(spv::OpSelect, tU32, { spv.EmitOpRes(spv::OpULessThan, tBool, { sel, u4 }), v03, v45 });
						}
						return spv.EmitOpRes(spv::OpCompositeConstruct, tUVec4, { outC[0], outC[1], outC[2], outC[3] });
					};

					const auto& attrUfM = ufMembers[static_cast<size_t>(UfMemberKind::AttrDecodeFlags)];
					SpvId ptrUfUVec4 = spv.TypePointer(spv::StorageClassUniform, tUVec4);
					SpvId ptrUfU32 = spv.TypePointer(spv::StorageClassUniform, tU32);
					SpvId attrMemberConst = spv.ConstI32(attrUfM.memberIndex);

					if (numAttrs == 1)
					{
						SpvId raw0 = spv.EmitOpRes(spv::OpLoad, tUVec4, { attrVars[0] });
						SpvId fPtr = spv.EmitOpRes(spv::OpAccessChain, ptrUfU32, { ufBlockVar, attrMemberConst, spv.ConstI32(0), u0 });
						SpvId flg0 = spv.EmitOpRes(spv::OpLoad, tU32, { fPtr });
						decodedAttrVec[0] = emitDecodeVec4(raw0, flg0);
					}
					else
					{
						SpvId ptrFnUVec4 = spv.TypePointer(spv::StorageClassFunction, tUVec4);
						for (uint32_t k = 0; k < numAttrs; k++)
						{
							SpvId rawK = spv.EmitOpRes(spv::OpLoad, tUVec4, { attrVars[k] });
							SpvId dstPtr = spv.EmitOpRes(spv::OpAccessChain, ptrFnUVec4, { attrArrVar, spv.ConstU32(k) });
							spv.EmitOp(spv::OpStore, { dstPtr, rawK });
						}

						// Runtime-opaque bound == numAttrs (bit 31 of uf_attrDecodeFlags[0].x is always 0)
						// Prevents driver NIR/ACO from unrolling the loop N times while preserving zero ABI change.
						SpvId f0Ptr = spv.EmitOpRes(spv::OpAccessChain, ptrUfU32, { ufBlockVar, attrMemberConst, spv.ConstI32(0), u0 });
						SpvId f0 = spv.EmitOpRes(spv::OpLoad, tU32, { f0Ptr });
						SpvId limit = spv.EmitOpRes(spv::OpIAdd, tU32, { spv.ConstU32(numAttrs), spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { f0, spv.ConstU32(31u) }) });

						SpvId hdrLbl = spv.AllocId(), bodyLbl = spv.AllocId(), contLbl = spv.AllocId(), mergeLbl = spv.AllocId();
						spv.EmitBranch(hdrLbl);
						spv.EmitLabel(hdrLbl);
						SpvId curIdx = spv.EmitOpRes(spv::OpLoad, tU32, { attrLoopIdxVar });
						SpvId cond = spv.EmitOpRes(spv::OpULessThan, tBool, { curIdx, limit });
						spv.EmitLoopMerge(mergeLbl, contLbl, spv::LoopControlDontUnrollMask);
						spv.EmitBranchConditional(cond, bodyLbl, mergeLbl);

						spv.EmitLabel(bodyLbl);
						SpvId elemPtr = spv.EmitOpRes(spv::OpAccessChain, ptrFnUVec4, { attrArrVar, curIdx });
						SpvId rawCur = spv.EmitOpRes(spv::OpLoad, tUVec4, { elemPtr });
						SpvId vecIdx = spv.EmitOpRes(spv::OpShiftRightLogical, tU32, { curIdx, u2 });
						SpvId compIdx = spv.EmitOpRes(spv::OpBitwiseAnd, tU32, { curIdx, u3 });
						SpvId fVecPtr = spv.EmitOpRes(spv::OpAccessChain, ptrUfUVec4, { ufBlockVar, attrMemberConst, vecIdx });
						SpvId fVec = spv.EmitOpRes(spv::OpLoad, tUVec4, { fVecPtr });
						SpvId flgCur = spv.EmitOpRes(spv::OpVectorExtractDynamic, tU32, { fVec, compIdx });
						SpvId decCur = emitDecodeVec4(rawCur, flgCur);
						spv.EmitOp(spv::OpStore, { elemPtr, decCur });
						spv.EmitBranch(contLbl);

						spv.EmitLabel(contLbl);
						SpvId nextIdx = spv.EmitOpRes(spv::OpIAdd, tU32, { curIdx, u1 });
						spv.EmitOp(spv::OpStore, { attrLoopIdxVar, nextIdx });
						spv.EmitBranch(hdrLbl);

						spv.EmitLabel(mergeLbl);
						for (uint32_t k = 0; k < numAttrs; k++)
						{
							SpvId decKPtr = spv.EmitOpRes(spv::OpAccessChain, ptrFnUVec4, { attrArrVar, spv.ConstU32(k) });
							decodedAttrVec[k] = spv.EmitOpRes(spv::OpLoad, tUVec4, { decKPtr });
						}
					}
				}

				const auto& insts = ir.Insts();
				std::vector<SpvId> ssaToSpv(insts.size(), 0);

				// Map each member index in ufBlock back to UfMemberLayout for fast AccessChain
				std::vector<const UfMemberLayout*> memberByIdx(ufBlockMemberCount, nullptr);
				for (const auto& m : ufMembers)
				{
					if (m.memberIndex >= 0)
						memberByIdx[m.memberIndex] = &m;
				}

				struct IfFrame { SpvId elseLabel; SpvId mergeLabel; bool hasElse; };
				struct LoopFrame { SpvId headerLabel; SpvId bodyLabel; SpvId continueLabel; SpvId mergeLabel; };
				std::vector<IfFrame> ifStack;
				std::vector<LoopFrame> loopStack;

				// Pre-scan which If instructions have a matching Else
				std::vector<bool> ifHasElse(insts.size(), false);
				{
					std::vector<size_t> stk;
					for (size_t idx = 0; idx < insts.size(); idx++)
					{
						if (!insts[idx].live) continue;
						if (insts[idx].op == IrOp::If) stk.push_back(idx);
						else if (insts[idx].op == IrOp::Else && !stk.empty()) ifHasElse[stk.back()] = true;
						else if (insts[idx].op == IrOp::EndIf && !stk.empty()) stk.pop_back();
					}
				}

				uint32_t liveInstCount = 0;
				for (size_t idx = 0; idx < insts.size(); idx++)
				{
					const IrInst& ins = insts[idx];
					if (!ins.live) continue;
					liveInstCount++;

					auto A = [&](int k) -> SpvId { return ssaToSpv[ins.args[k]]; };
					SpvId resT = spvType(ins.type);

					switch (ins.op)
					{
					case IrOp::ConstF32: ssaToSpv[idx] = spv.ConstF32Bits(ins.imm0); break;
					case IrOp::ConstI32: ssaToSpv[idx] = spv.ConstI32(static_cast<int32_t>(ins.imm0)); break;
					case IrOp::ConstU32: ssaToSpv[idx] = spv.ConstU32(ins.imm0); break;
					case IrOp::ConstBool: ssaToSpv[idx] = spv.ConstBool(ins.imm0 != 0); break;

					case IrOp::Bitcast:
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpBitcast, resT, { A(0) });
						break;

					case IrOp::F32ToI32: ssaToSpv[idx] = spv.EmitOpRes(spv::OpConvertFToS, tI32, { A(0) }); break;
					case IrOp::F32ToU32: ssaToSpv[idx] = spv.EmitOpRes(spv::OpConvertFToU, tU32, { A(0) }); break;
					case IrOp::I32ToF32: ssaToSpv[idx] = spv.EmitOpRes(spv::OpConvertSToF, tF32, { A(0) }); break;
					case IrOp::U32ToF32: ssaToSpv[idx] = spv.EmitOpRes(spv::OpConvertUToF, tF32, { A(0) }); break;

					case IrOp::FAdd: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFAdd, tF32, { A(0), A(1) }); break;
					case IrOp::FSub: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFSub, tF32, { A(0), A(1) }); break;
					case IrOp::FMul: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFMul, tF32, { A(0), A(1) }); break;
					case IrOp::FDiv: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFDiv, tF32, { A(0), A(1) }); break;
					case IrOp::FNeg: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFNegate, tF32, { A(0) }); break;
					case IrOp::FAbs: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::FAbs, { A(0) }); break;
					case IrOp::FMin: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::FMin, { A(0), A(1) }); break;
					case IrOp::FMax: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::FMax, { A(0), A(1) }); break;
					case IrOp::FClamp: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::FClamp, { A(0), A(1), A(2) }); break;
					case IrOp::FFloor: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::Floor, { A(0) }); break;
					case IrOp::FFract: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::Fract, { A(0) }); break;
					case IrOp::FTrunc: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::Trunc, { A(0) }); break;
					case IrOp::FRoundEven: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::RoundEven, { A(0) }); break;
					case IrOp::FExp2: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::Exp2, { A(0) }); break;
					case IrOp::FLog2: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::Log2, { A(0) }); break;
					case IrOp::FSqrt: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::Sqrt, { A(0) }); break;
					case IrOp::FSin: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::Sin, { A(0) }); break;
					case IrOp::FCos: ssaToSpv[idx] = spv.EmitGlslExt(tF32, GlslStd450::Cos, { A(0) }); break;
					case IrOp::FIsInf: ssaToSpv[idx] = spv.EmitOpRes(spv::OpIsInf, tBool, { A(0) }); break;
					case IrOp::UnpackHalf2x16Lo:
					{
						SpvId v2 = spv.EmitGlslExt(tVec2, GlslStd450::UnpackHalf2x16, { A(0) });
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { v2, 0 });
						break;
					}
					case IrOp::UnpackHalf2x16Hi:
					{
						SpvId v2 = spv.EmitGlslExt(tVec2, GlslStd450::UnpackHalf2x16, { A(0) });
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { v2, 1 });
						break;
					}

					case IrOp::IAdd: ssaToSpv[idx] = spv.EmitOpRes(spv::OpIAdd, resT, { A(0), A(1) }); break;
					case IrOp::ISub: ssaToSpv[idx] = spv.EmitOpRes(spv::OpISub, resT, { A(0), A(1) }); break;
					case IrOp::IMul: ssaToSpv[idx] = spv.EmitOpRes(spv::OpIMul, resT, { A(0), A(1) }); break;
					case IrOp::BitAnd: ssaToSpv[idx] = spv.EmitOpRes(spv::OpBitwiseAnd, resT, { A(0), A(1) }); break;
					case IrOp::BitOr: ssaToSpv[idx] = spv.EmitOpRes(spv::OpBitwiseOr, resT, { A(0), A(1) }); break;
					case IrOp::BitXor: ssaToSpv[idx] = spv.EmitOpRes(spv::OpBitwiseXor, resT, { A(0), A(1) }); break;
					case IrOp::BitNot: ssaToSpv[idx] = spv.EmitOpRes(spv::OpNot, resT, { A(0) }); break;
					case IrOp::Shl: ssaToSpv[idx] = spv.EmitOpRes(spv::OpShiftLeftLogical, resT, { A(0), A(1) }); break;
					case IrOp::LShr: ssaToSpv[idx] = spv.EmitOpRes(spv::OpShiftRightLogical, resT, { A(0), A(1) }); break;
					case IrOp::AShr: ssaToSpv[idx] = spv.EmitOpRes(spv::OpShiftRightArithmetic, resT, { A(0), A(1) }); break;
					case IrOp::SMin: ssaToSpv[idx] = spv.EmitGlslExt(tI32, GlslStd450::SMin, { A(0), A(1) }); break;
					case IrOp::SMax: ssaToSpv[idx] = spv.EmitGlslExt(tI32, GlslStd450::SMax, { A(0), A(1) }); break;
					case IrOp::UMin: ssaToSpv[idx] = spv.EmitGlslExt(tU32, GlslStd450::UMin, { A(0), A(1) }); break;
					case IrOp::UMax: ssaToSpv[idx] = spv.EmitGlslExt(tU32, GlslStd450::UMax, { A(0), A(1) }); break;
					case IrOp::BitFieldSExtract: ssaToSpv[idx] = spv.EmitOpRes(spv::OpBitFieldSExtract, tI32, { A(0), A(1), A(2) }); break;

					case IrOp::FOEq: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFOrdEqual, tBool, { A(0), A(1) }); break;
					case IrOp::FONe: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFUnordNotEqual, tBool, { A(0), A(1) }); break;
					case IrOp::FOLt: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFOrdLessThan, tBool, { A(0), A(1) }); break;
					case IrOp::FOLe: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFOrdLessThanEqual, tBool, { A(0), A(1) }); break;
					case IrOp::FOGt: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFOrdGreaterThan, tBool, { A(0), A(1) }); break;
					case IrOp::FOGe: ssaToSpv[idx] = spv.EmitOpRes(spv::OpFOrdGreaterThanEqual, tBool, { A(0), A(1) }); break;
					case IrOp::IEq: ssaToSpv[idx] = spv.EmitOpRes(spv::OpIEqual, tBool, { A(0), A(1) }); break;
					case IrOp::INe: ssaToSpv[idx] = spv.EmitOpRes(spv::OpINotEqual, tBool, { A(0), A(1) }); break;
					case IrOp::SLt: ssaToSpv[idx] = spv.EmitOpRes(spv::OpSLessThan, tBool, { A(0), A(1) }); break;
					case IrOp::SLe: ssaToSpv[idx] = spv.EmitOpRes(spv::OpSLessThanEqual, tBool, { A(0), A(1) }); break;
					case IrOp::SGt: ssaToSpv[idx] = spv.EmitOpRes(spv::OpSGreaterThan, tBool, { A(0), A(1) }); break;
					case IrOp::SGe: ssaToSpv[idx] = spv.EmitOpRes(spv::OpSGreaterThanEqual, tBool, { A(0), A(1) }); break;
					case IrOp::ULt: ssaToSpv[idx] = spv.EmitOpRes(spv::OpULessThan, tBool, { A(0), A(1) }); break;
					case IrOp::ULe: ssaToSpv[idx] = spv.EmitOpRes(spv::OpULessThanEqual, tBool, { A(0), A(1) }); break;
					case IrOp::UGt: ssaToSpv[idx] = spv.EmitOpRes(spv::OpUGreaterThan, tBool, { A(0), A(1) }); break;
					case IrOp::UGe: ssaToSpv[idx] = spv.EmitOpRes(spv::OpUGreaterThanEqual, tBool, { A(0), A(1) }); break;

					case IrOp::LogAnd: ssaToSpv[idx] = spv.EmitOpRes(spv::OpLogicalAnd, tBool, { A(0), A(1) }); break;
					case IrOp::LogOr: ssaToSpv[idx] = spv.EmitOpRes(spv::OpLogicalOr, tBool, { A(0), A(1) }); break;
					case IrOp::LogNot: ssaToSpv[idx] = spv.EmitOpRes(spv::OpLogicalNot, tBool, { A(0) }); break;
					case IrOp::Select: ssaToSpv[idx] = spv.EmitOpRes(spv::OpSelect, resT, { A(0), A(1), A(2) }); break;

					case IrOp::VarLoad:
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, resT, { spvLocalVars[ins.imm0] });
						break;
					case IrOp::VarStore:
						spv.EmitOp(spv::OpStore, { spvLocalVars[ins.imm0], A(0) });
						break;

					case IrOp::LoadBuiltinVertexId:
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, tI32, { varVertexId });
						break;
					case IrOp::LoadBuiltinInstanceId:
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, tI32, { varInstanceId });
						break;
					case IrOp::LoadBuiltinFragCoord:
					{
						SpvId ptrT = spv.TypePointer(spv::StorageClassInput, tF32);
						SpvId ptr = spv.EmitOpRes(spv::OpAccessChain, ptrT, { varFragCoord, spv.ConstU32(ins.imm0) });
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, tF32, { ptr });
						break;
					}
					case IrOp::LoadBuiltinPointCoord:
					{
						SpvId ptrT = spv.TypePointer(spv::StorageClassInput, tF32);
						SpvId ptr = spv.EmitOpRes(spv::OpAccessChain, ptrT, { varPointCoord, spv.ConstU32(ins.imm0) });
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, tF32, { ptr });
						break;
					}
					case IrOp::LoadBuiltinFrontFacing:
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, tBool, { varFrontFacing });
						break;
					case IrOp::LoadVertexAttr:
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpCompositeExtract, tU32, { decodedAttrVec[ins.imm0], ins.imm1 });
						break;
					case IrOp::LoadPsVarying:
					{
						SpvId ptrT = spv.TypePointer(spv::StorageClassInput, tF32);
						SpvId ptr = spv.EmitOpRes(spv::OpAccessChain, ptrT, { psInVars[ins.imm0], spv.ConstU32(ins.imm1) });
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, tF32, { ptr });
						break;
					}
					case IrOp::LoadUniformBlockScalar:
					{
						const UfMemberLayout* m = memberByIdx[ins.imm0];
						SpvId ptrT = spv.TypePointer(spv::StorageClassUniform, resT);
						std::vector<uint32_t> ops = { ufBlockVar, spv.ConstI32(static_cast<int32_t>(ins.imm0)) };
						if (m->arrayCount > 0)
						{
							ops.push_back(ins.numArgs > 0 ? A(0) : spv.ConstI32(static_cast<int32_t>(ins.imm1)));
							if (m->vecWidth > 1)
								ops.push_back(spv.ConstU32(ins.imm2));
						}
						else if (m->vecWidth > 1)
						{
							ops.push_back(spv.ConstU32(ins.imm1));
						}
						SpvId ptr = spv.EmitOpResVec(spv::OpAccessChain, ptrT, ops);
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, resT, { ptr });
						break;
					}
					case IrOp::LoadCbankScalar:
					{
						SpvId ptrT = spv.TypePointer(spv::StorageClassUniform, tF32);
						SpvId arrIdx = (ins.numArgs > 0) ? A(0) : spv.ConstI32(static_cast<int32_t>(ins.imm1));
						SpvId ptr = spv.EmitOpRes(spv::OpAccessChain, ptrT, { cbankVars[ins.imm0], spv.ConstI32(0), arrIdx, spv.ConstU32(ins.imm2) });
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpLoad, tF32, { ptr });
						break;
					}
					case IrOp::TexSample:
					{
						uint32_t tu = ins.imm0;
						auto kind = static_cast<TexOpKind>(ins.imm1 & 0xFFu);
						auto dim = static_cast<Latte::E_DIM>((ins.imm1 >> 8) & 0xFFu);
						bool hasOffset = (ins.imm1 & (1u << 16)) != 0;
						bool lodConstZeroCube = (ins.imm1 & (1u << 17)) != 0;

						SpvId sampledImg = spv.EmitOpRes(spv::OpLoad, texSampledTypes[tu], { texVars[tu] });

						SpvId coordId = 0;
						int coordCount = (dim == Latte::E_DIM::DIM_1D) ? 1 :
							(dim == Latte::E_DIM::DIM_2D || dim == Latte::E_DIM::DIM_2D_MSAA) ? 2 :
							(dim == Latte::E_DIM::DIM_3D || dim == Latte::E_DIM::DIM_2D_ARRAY) ? 3 : 4;
						if (coordCount == 1)
							coordId = A(0);
						else if (coordCount == 2)
							coordId = spv.EmitOpRes(spv::OpCompositeConstruct, tVec2, { A(0), A(1) });
						else if (coordCount == 3)
							coordId = spv.EmitOpRes(spv::OpCompositeConstruct, tVec3, { A(0), A(1), A(2) });
						else
							coordId = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { A(0), A(1), A(2), A(3) });

						SpvId offsetConst = 0;
						if (hasOffset)
						{
							int32_t ox = static_cast<int8_t>(ins.imm2 & 0xFFu);
							int32_t oy = static_cast<int8_t>((ins.imm2 >> 8) & 0xFFu);
							int32_t oz = static_cast<int8_t>((ins.imm2 >> 16) & 0xFFu);
							if (dim == Latte::E_DIM::DIM_1D)
								offsetConst = spv.ConstI32(ox);
							else if (dim == Latte::E_DIM::DIM_2D || dim == Latte::E_DIM::DIM_2D_MSAA || dim == Latte::E_DIM::DIM_2D_ARRAY)
								offsetConst = spv.ConstComposite(spv.TypeVec(tI32, 2), { spv.ConstI32(ox), spv.ConstI32(oy) });
							else if (dim == Latte::E_DIM::DIM_3D)
								offsetConst = spv.ConstComposite(spv.TypeVec(tI32, 3), { spv.ConstI32(ox), spv.ConstI32(oy), spv.ConstI32(oz) });
						}

						if (kind == TexOpKind::Gather)
						{
							ssaToSpv[idx] = spv.EmitOpRes(spv::OpImageGather, tVec4, { sampledImg, coordId, spv.ConstI32(0) });
						}
						else if (kind == TexOpKind::SampleLod)
						{
							SpvId lodVal = lodConstZeroCube ? spv.ConstF32(0.0f) : A(coordCount);
							uint32_t mask = spv::ImageOperandsLodMask | (hasOffset ? spv::ImageOperandsConstOffsetMask : 0u);
							std::vector<uint32_t> ops = { sampledImg, coordId, mask, lodVal };
							if (hasOffset) ops.push_back(offsetConst);
							ssaToSpv[idx] = spv.EmitOpResVec(spv::OpImageSampleExplicitLod, tVec4, ops);
						}
						else if (kind == TexOpKind::SampleBias)
						{
							SpvId biasVal = A(coordCount);
							uint32_t mask = spv::ImageOperandsBiasMask | (hasOffset ? spv::ImageOperandsConstOffsetMask : 0u);
							std::vector<uint32_t> ops = { sampledImg, coordId, mask, biasVal };
							if (hasOffset) ops.push_back(offsetConst);
							ssaToSpv[idx] = spv.EmitOpResVec(spv::OpImageSampleImplicitLod, tVec4, ops);
						}
						else
						{
							if (hasOffset)
								ssaToSpv[idx] = spv.EmitOpRes(spv::OpImageSampleImplicitLod, tVec4, { sampledImg, coordId, spv::ImageOperandsConstOffsetMask, offsetConst });
							else
								ssaToSpv[idx] = spv.EmitOpRes(spv::OpImageSampleImplicitLod, tVec4, { sampledImg, coordId });
						}
						break;
					}
					case IrOp::TexExtractChan:
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpCompositeExtract, tF32, { A(0), ins.imm0 });
						break;
					case IrOp::TexQueryLevels:
					{
						spv.AddCapability(spv::CapabilityImageQuery);
						SpvId si = spv.EmitOpRes(spv::OpLoad, texSampledTypes[ins.imm0], { texVars[ins.imm0] });
						SpvId img = spv.EmitOpRes(spv::OpImage, texImgTypes[ins.imm0], { si });
						ssaToSpv[idx] = spv.EmitOpRes(spv::OpImageQueryLevels, tI32, { img });
						break;
					}
					case IrOp::TexQuerySize:
					{
						spv.AddCapability(spv::CapabilityImageQuery);
						auto dim = shader->textureUnitDim[ins.imm0];
						SpvId si = spv.EmitOpRes(spv::OpLoad, texSampledTypes[ins.imm0], { texVars[ins.imm0] });
						SpvId img = spv.EmitOpRes(spv::OpImage, texImgTypes[ins.imm0], { si });
						if (dim == Latte::E_DIM::DIM_1D)
						{
							ssaToSpv[idx] = spv.EmitOpRes(spv::OpImageQuerySizeLod, tI32, { img, A(0) });
						}
						else
						{
							uint32_t szComps = (dim == Latte::E_DIM::DIM_2D || dim == Latte::E_DIM::DIM_2D_MSAA) ? 2u : 3u;
							SpvId szVec = spv.EmitOpRes(spv::OpImageQuerySizeLod, spv.TypeVec(tI32, szComps), { img, A(0) });
							ssaToSpv[idx] = spv.EmitOpRes(spv::OpCompositeExtract, tI32, { szVec, ins.imm1 });
						}
						break;
					}
					case IrOp::StorePosition:
					{
						SpvId v = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { A(0), A(1), A(2), A(3) });
						SpvId ptrT = spv.TypePointer(spv::StorageClassOutput, tVec4);
						SpvId ptr = spv.EmitOpRes(spv::OpAccessChain, ptrT, { varPerVertex, spv.ConstI32(0) });
						spv.EmitOp(spv::OpStore, { ptr, v });
						break;
					}
					case IrOp::StorePointSize:
					{
						SpvId ptrT = spv.TypePointer(spv::StorageClassOutput, tF32);
						SpvId ptr = spv.EmitOpRes(spv::OpAccessChain, ptrT, { varPerVertex, spv.ConstI32(1) });
						spv.EmitOp(spv::OpStore, { ptr, A(0) });
						break;
					}
					case IrOp::StoreVsVarying:
					{
						SpvId ptrT = spv.TypePointer(spv::StorageClassOutput, tF32);
						SpvId ptr = spv.EmitOpRes(spv::OpAccessChain, ptrT, { vsOutVars[ins.imm0], spv.ConstU32(ins.imm1) });
						spv.EmitOp(spv::OpStore, { ptr, A(0) });
						break;
					}
					case IrOp::StorePixelColor:
					{
						SpvId v = spv.EmitOpRes(spv::OpCompositeConstruct, tVec4, { A(0), A(1), A(2), A(3) });
						spv.EmitOp(spv::OpStore, { psOutVars[ins.imm0], v });
						break;
					}
					case IrOp::StoreFragDepth:
						spv.EmitOp(spv::OpStore, { varFragDepth, A(0) });
						break;
					case IrOp::StoreStreamout:
					{
						SpvId ptrT = spv.TypePointer(spv::StorageClassStorageBuffer, tI32);
						SpvId ptr = spv.EmitOpRes(spv::OpAccessChain, ptrT, { streamoutVar, spv.ConstI32(0), A(0) });
						spv.EmitOp(spv::OpStore, { ptr, A(1) });
						break;
					}
					case IrOp::DiscardIf:
					{
						SpvId killLbl = spv.AllocId();
						SpvId mergeLbl = spv.AllocId();
						spv.EmitSelectionMerge(mergeLbl);
						spv.EmitBranchConditional(A(0), killLbl, mergeLbl);
						spv.EmitLabel(killLbl);
						spv.EmitKill();
						spv.EmitLabel(mergeLbl);
						break;
					}
					case IrOp::If:
					{
						SpvId thenLbl = spv.AllocId();
						SpvId mergeLbl = spv.AllocId();
						bool hasEl = ifHasElse[idx];
						SpvId elseLbl = hasEl ? spv.AllocId() : mergeLbl;
						spv.EmitSelectionMerge(mergeLbl);
						spv.EmitBranchConditional(A(0), thenLbl, elseLbl);
						spv.EmitLabel(thenLbl);
						ifStack.push_back({ elseLbl, mergeLbl, hasEl });
						break;
					}
					case IrOp::Else:
					{
						auto& fr = ifStack.back();
						spv.EmitBranch(fr.mergeLabel);
						spv.EmitLabel(fr.elseLabel);
						break;
					}
					case IrOp::EndIf:
					{
						auto fr = ifStack.back();
						ifStack.pop_back();
						spv.EmitBranch(fr.mergeLabel);
						spv.EmitLabel(fr.mergeLabel);
						break;
					}
					case IrOp::LoopBegin:
					{
						SpvId hdr = spv.AllocId();
						SpvId body = spv.AllocId();
						SpvId cont = spv.AllocId();
						SpvId merge = spv.AllocId();
						spv.EmitBranch(hdr);
						spv.EmitLabel(hdr);
						spv.EmitLoopMerge(merge, cont);
						spv.EmitBranch(body);
						spv.EmitLabel(body);
						loopStack.push_back({ hdr, body, cont, merge });
						break;
					}
					case IrOp::LoopBreakIf:
					{
						auto& lp = loopStack.back();
						SpvId nextLbl = spv.AllocId();
						spv.EmitSelectionMerge(nextLbl);
						spv.EmitBranchConditional(A(0), lp.mergeLabel, nextLbl);
						spv.EmitLabel(nextLbl);
						break;
					}
					case IrOp::LoopEnd:
					{
						auto lp = loopStack.back();
						loopStack.pop_back();
						spv.EmitBranch(lp.continueLabel);
						spv.EmitLabel(lp.continueLabel);
						spv.EmitBranch(lp.headerLabel);
						spv.EmitLabel(lp.mergeLabel);
						break;
					}
					}
				}

				spv.EndMainFunction();
				std::vector<uint32_t> bin = spv.Finish();
				if (outStats)
				{
					outStats->irInstCount = static_cast<uint32_t>(insts.size());
					outStats->liveIrInstCount = liveInstCount;
					outStats->localVarCount = liveLocalCount;
					outStats->spirvWordCount = static_cast<uint32_t>(bin.size());
				}
				return bin;
			}
		};
	}

	bool TranslateToSpirv(
		LatteDecompilerShaderContext* shaderContext,
		LatteDecompilerShader* shader,
		std::vector<uint32_t>& outSpirv,
		const char** outRejectReason,
		TranslateStats* outStats)
	{
		Translator tr;
		tr.ctx = shaderContext;
		tr.shader = shader;

		if (!tr.CheckEligibility() || !tr.BuildResourceLayouts())
		{
			if (outRejectReason) *outRejectReason = tr.rejectReason;
			return false;
		}
		tr.AnalyzeControlFlowVars();
		tr.EmitShaderPreamble();
		if (!tr.LowerCFInstructions())
		{
			if (outRejectReason) *outRejectReason = tr.rejectReason;
			return false;
		}
		tr.ir.RunDCE();
		outSpirv = tr.EmitSpirv(outStats);
		if (outRejectReason) *outRejectReason = nullptr;
		return true;
	}
}
