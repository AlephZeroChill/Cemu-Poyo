#include "Cafe/HW/Latte/Core/LatteConst.h"
#include "Cafe/HW/Latte/Core/LatteShaderAssembly.h"
#include "Cafe/HW/Latte/ISA/RegDefines.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteDraw.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "util/helpers/StringBuf.h"

#define _CRLF	"\r\n"

void _readLittleEndianAttributeU32x4(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder = attrDataSem{};" _CRLF, attributeInputIndex);
}

void _readLittleEndianAttributeU32x3(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder = uvec4(attrDataSem{}.xyz,0);" _CRLF, attributeInputIndex);
}

void _readLittleEndianAttributeU32x2(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder = uvec4(attrDataSem{}.xy,0,0);" _CRLF, attributeInputIndex);
}

void _readLittleEndianAttributeU32x1(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder = uvec4(attrDataSem{}.x,0,0,0);" _CRLF, attributeInputIndex);
}

void _readLittleEndianAttributeU16x2(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder = uvec4(attrDataSem{}.xy,0,0);" _CRLF, attributeInputIndex);
}

void _readLittleEndianAttributeU16x4(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder = attrDataSem{};" _CRLF, attributeInputIndex);
}

void _readBigEndianAttributeU32x4(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder = attrDataSem{};" _CRLF, attributeInputIndex);
	src->add("attrDecoder = (attrDecoder>>24)|((attrDecoder>>8)&0xFF00)|((attrDecoder<<8)&0xFF0000)|((attrDecoder<<24));" _CRLF);
}

void _readBigEndianAttributeU32x3(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder.xyz = attrDataSem{}.xyz;" _CRLF, attributeInputIndex);
	src->add("attrDecoder.xyz = (attrDecoder.xyz>>24)|((attrDecoder.xyz>>8)&0xFF00)|((attrDecoder.xyz<<8)&0xFF0000)|((attrDecoder.xyz<<24));" _CRLF);
	src->add("attrDecoder.w = 0;" _CRLF);
}

void _readBigEndianAttributeU32x2(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder.xy = attrDataSem{}.xy;" _CRLF, attributeInputIndex);
	src->add("attrDecoder.xy = (attrDecoder.xy>>24)|((attrDecoder.xy>>8)&0xFF00)|((attrDecoder.xy<<8)&0xFF0000)|((attrDecoder.xy<<24));" _CRLF);
	src->add("attrDecoder.z = 0;" _CRLF);
	src->add("attrDecoder.w = 0;" _CRLF);
}

void _readBigEndianAttributeU32x1(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder.x = attrDataSem{}.x;" _CRLF, attributeInputIndex);
	src->add("attrDecoder.x = (attrDecoder.x>>24)|((attrDecoder.x>>8)&0xFF00)|((attrDecoder.x<<8)&0xFF0000)|((attrDecoder.x<<24));" _CRLF);
	src->add("attrDecoder.y = 0;" _CRLF);
	src->add("attrDecoder.z = 0;" _CRLF);
	src->add("attrDecoder.w = 0;" _CRLF);
}

void _readBigEndianAttributeU16x1(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder.xy = attrDataSem{}.xy;" _CRLF, attributeInputIndex);
	src->add("attrDecoder.x = ((attrDecoder.x>>8)&0xFF)|((attrDecoder.x<<8)&0xFF00);" _CRLF);
	src->add("attrDecoder.y = 0;" _CRLF);
	src->add("attrDecoder.z = 0;" _CRLF);
	src->add("attrDecoder.w = 0;" _CRLF);
}

void _readBigEndianAttributeU16x2(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder.xy = attrDataSem{}.xy;" _CRLF, attributeInputIndex);
	src->add("attrDecoder.xy = ((attrDecoder.xy>>8)&0xFF)|((attrDecoder.xy<<8)&0xFF00);" _CRLF);
	src->add("attrDecoder.z = 0;" _CRLF);
	src->add("attrDecoder.w = 0;" _CRLF);
}

void _readBigEndianAttributeU16x4(LatteDecompilerShader* shaderContext, StringBuf* src, uint32 attributeInputIndex)
{
	src->addFmt("attrDecoder.xyzw = attrDataSem{}.xyzw;" _CRLF, attributeInputIndex);
	src->add("attrDecoder = ((attrDecoder>>8)&0xFF)|((attrDecoder<<8)&0xFF00);" _CRLF);
}

void LatteDecompiler_emitAttributeDecodeGLSL(LatteDecompilerShader* shaderContext, StringBuf* src, LatteParsedFetchShaderAttribute* attrib)
{
	if (attrib->attributeBufferIndex >= Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS)
	{
		src->add("attrDecoder = ivec4(0);" _CRLF);
		return;
	}

	uint32 attributeInputIndex = attrib->semanticId;
	if( attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U32 )
	{
		if( attrib->format == Latte::E_HWFMT::HWFMT_32_32_32_32_FLOAT && attrib->nfa == 2 )
		{
			_readBigEndianAttributeU32x4(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_32_32_32_FLOAT && attrib->nfa == 2 )
		{
			_readBigEndianAttributeU32x3(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_32_32_FLOAT && attrib->nfa == 2 )
		{
			_readBigEndianAttributeU32x2(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_32_FLOAT && attrib->nfa == 2 )
		{
			_readBigEndianAttributeU32x1(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_2_10_10_10 && attrib->nfa == 0 )
		{
			_readBigEndianAttributeU32x1(shaderContext, src, attributeInputIndex);
			// Bayonetta 2 uses this format to store normals
			src->add("attrDecoder.xyzw = uvec4((attrDecoder.x>>0)&0x3FF,(attrDecoder.x>>10)&0x3FF,(attrDecoder.x>>20)&0x3FF,(attrDecoder.x>>30)&0x3);" _CRLF);
			if (attrib->isSigned != 0)
			{
				src->add("if( (attrDecoder.x&0x200) != 0 ) attrDecoder.x |= 0xFFFFFC00;" _CRLF);
				src->add("if( (attrDecoder.y&0x200) != 0 ) attrDecoder.y |= 0xFFFFFC00;" _CRLF);
				src->add("if( (attrDecoder.z&0x200) != 0 ) attrDecoder.z |= 0xFFFFFC00;" _CRLF);
				src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/511.0,-1.0));" _CRLF);
				src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/511.0,-1.0));" _CRLF);
				src->add("attrDecoder.z = floatBitsToUint(max(float(int(attrDecoder.z))/511.0,-1.0));" _CRLF);
			}
			else
			{
				src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/1023.0,-1.0));" _CRLF);
				src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/1023.0,-1.0));" _CRLF);
				src->add("attrDecoder.z = floatBitsToUint(max(float(int(attrDecoder.z))/1023.0,-1.0));" _CRLF);
			}
			src->add("attrDecoder.w = floatBitsToUint(float(attrDecoder.w) * (1.0 / 3.0));" _CRLF);

		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_32_32_32_32 && attrib->nfa == 1 && attrib->isSigned == 0 )
		{
			_readBigEndianAttributeU32x4(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_32_32_32 && attrib->nfa == 1 && attrib->isSigned == 0 )
		{
			_readBigEndianAttributeU32x3(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_32_32 && attrib->nfa == 1 && attrib->isSigned == 0 )
		{
			_readBigEndianAttributeU32x2(shaderContext, src, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_32 && attrib->nfa == 1 && attrib->isSigned == 0)
		{
			_readBigEndianAttributeU32x1(shaderContext, src, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_32 && attrib->nfa == 1 && attrib->isSigned == 1)
		{
			// we can just read the signed s32 as a u32 since no sign-extension is necessary
			_readBigEndianAttributeU32x1(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 0 && attrib->isSigned == 0 )
		{
			// seen in Minecraft Wii U Edition
			src->addFmt("attrDecoder.xyzw = floatBitsToUint(vec4(attrDataSem{}.wzyx)/255.0);" _CRLF, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 0 && attrib->isSigned != 0 )
		{
			// seen in Minecraft Wii U Edition
			src->addFmt("attrDecoder.xyzw = attrDataSem{}.wzyx;" _CRLF, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x80) != 0 ) attrDecoder.x |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.y&0x80) != 0 ) attrDecoder.y |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.z&0x80) != 0 ) attrDecoder.z |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.w&0x80) != 0 ) attrDecoder.w |= 0xFFFFFF00;" _CRLF);
			src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/127.0,-1.0));" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/127.0,-1.0));" _CRLF);
			src->add("attrDecoder.z = floatBitsToUint(max(float(int(attrDecoder.z))/127.0,-1.0));" _CRLF);
			src->add("attrDecoder.w = floatBitsToUint(max(float(int(attrDecoder.w))/127.0,-1.0));" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 1 && attrib->isSigned == 0 )
		{
			// seen in Minecraft Wii U Edition
			src->addFmt("attrDecoder.xyzw = attrDataSem{}.wzyx;" _CRLF, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 2 && attrib->isSigned == 0)
		{
			// seen in Ben 10 Omniverse
			src->addFmt("attrDecoder.xyzw = floatBitsToUint(vec4(attrDataSem{}.wzyx));" _CRLF, attributeInputIndex);
		}
		else
		{
			cemuLog_log(LogType::Force, "_emitAttributeDecodeGLSL(): Unsupported fmt {:02x} nfa {} signed {} endian {}\n", attrib->format, attrib->nfa, attrib->isSigned, attrib->endianSwap);
			cemu_assert_unimplemented();
		}
	}
	else if( attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_NONE )
	{
		if( attrib->format == Latte::E_HWFMT::HWFMT_32_32_32_32_FLOAT && attrib->nfa == 2 )
		{
			_readLittleEndianAttributeU32x4(shaderContext, src, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_32_32_32_FLOAT && attrib->nfa == 2)
		{
			_readLittleEndianAttributeU32x3(shaderContext, src, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_32_32_FLOAT && attrib->nfa == 2)
		{
			// seen in Cities of Gold
			_readLittleEndianAttributeU32x2(shaderContext, src, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_32 && attrib->nfa == 1 && attrib->isSigned == 0)
		{
			// seen in Nano Assault Neo
			_readLittleEndianAttributeU32x1(shaderContext, src, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_2_10_10_10 && attrib->nfa == 0 && attrib->isSigned == 0)
		{
			// seen in Fast Racing Neo
			_readLittleEndianAttributeU32x1(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.xyzw = uvec4((attrDecoder.x>>0)&0x3FF,(attrDecoder.x>>10)&0x3FF,(attrDecoder.x>>20)&0x3FF,(attrDecoder.x>>30)&0x3);" _CRLF);
			src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/1023.0,-1.0));" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/1023.0,-1.0));" _CRLF);
			src->add("attrDecoder.z = floatBitsToUint(max(float(int(attrDecoder.z))/1023.0,-1.0));" _CRLF);
			src->add("attrDecoder.w = floatBitsToUint(float(attrDecoder.w) * (1.0 / 3.0));" _CRLF);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16 && attrib->nfa == 0 && attrib->isSigned != 0)
		{
			// seen in CoD ghosts
			_readLittleEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.z&0x8000) != 0 ) attrDecoder.z |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.w&0x8000) != 0 ) attrDecoder.w |= 0xFFFF0000;" _CRLF);
			src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.z = floatBitsToUint(max(float(int(attrDecoder.z))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.w = floatBitsToUint(max(float(int(attrDecoder.w))/32767.0,-1.0));" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16 && attrib->nfa == 2 && attrib->isSigned == 1 )
		{
			// seen in Rabbids Land
			_readLittleEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.z&0x8000) != 0 ) attrDecoder.z |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.w&0x8000) != 0 ) attrDecoder.w |= 0xFFFF0000;" _CRLF);
			src->add("attrDecoder.xyzw = floatBitsToUint(vec4(ivec4(attrDecoder)));" _CRLF);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16_FLOAT && attrib->nfa == 2)
		{
			// seen in Giana Sisters: Twisted Dreams
			_readLittleEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.xyzw = floatBitsToInt(vec4(unpackHalf2x16(attrDecoder.x|(attrDecoder.y<<16)),unpackHalf2x16(attrDecoder.z|(attrDecoder.w<<16))));" _CRLF);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16_16 && attrib->nfa == 0 && attrib->isSigned != 0)
		{
			// seen in Nano Assault Neo
			_readLittleEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/32767.0,-1.0));" _CRLF);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16_16_FLOAT && attrib->nfa == 2)
		{
			// seen in Giana Sisters: Twisted Dreams
			_readLittleEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.xy = floatBitsToUint(unpackHalf2x16(attrDecoder.x|(attrDecoder.y<<16)));" _CRLF);
			src->add("attrDecoder.zw = uvec2(0);" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 0 && attrib->isSigned == 0 )
		{
			src->addFmt("attrDecoder.xyzw = floatBitsToUint(vec4(attrDataSem{}.xyzw)/255.0);" _CRLF, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 0 && attrib->isSigned != 0 )
		{
			src->addFmt("attrDecoder.xyzw = attrDataSem{}.xyzw;" _CRLF, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x80) != 0 ) attrDecoder.x |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.y&0x80) != 0 ) attrDecoder.y |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.z&0x80) != 0 ) attrDecoder.z |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.w&0x80) != 0 ) attrDecoder.w |= 0xFFFFFF00;" _CRLF);
			src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/127.0,-1.0));" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/127.0,-1.0));" _CRLF);
			src->add("attrDecoder.z = floatBitsToUint(max(float(int(attrDecoder.z))/127.0,-1.0));" _CRLF);
			src->add("attrDecoder.w = floatBitsToUint(max(float(int(attrDecoder.w))/127.0,-1.0));" _CRLF);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 1 && attrib->isSigned == 0)
		{
			src->addFmt("attrDecoder.xyzw = attrDataSem{}.xyzw;" _CRLF, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 1 && attrib->isSigned != 0)
		{
			// seen in Sonic Lost World
			src->addFmt("attrDecoder.xyzw = attrDataSem{}.xyzw;" _CRLF, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x80) != 0 ) attrDecoder.x |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.y&0x80) != 0 ) attrDecoder.y |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.z&0x80) != 0 ) attrDecoder.z |= 0xFFFFFF00;" _CRLF);
			src->add("if( (attrDecoder.w&0x80) != 0 ) attrDecoder.w |= 0xFFFFFF00;" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->nfa == 2 && attrib->isSigned == 0 )
		{
			// seen in One Piece
			src->addFmt("attrDecoder.xyzw = floatBitsToInt(vec4(attrDataSem{}.xyzw));" _CRLF, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8 && attrib->nfa == 0 && attrib->isSigned == 0)
		{
			if( (attrib->offset&3) == 2 && LatteGPUState.glVendor == GLVENDOR_AMD && g_renderer->GetType() == RendererAPI::OpenGL )
			{
				// AMD workaround
				src->addFmt("attrDecoder.xy = floatBitsToUint(vec2(attrDataSem{}.zw)/255.0);" _CRLF, attributeInputIndex);
				src->add("attrDecoder.zw = uvec2(0);" _CRLF);
			}
			else
			{
				src->addFmt("attrDecoder.xy = floatBitsToUint(vec2(attrDataSem{}.xy)/255.0);" _CRLF, attributeInputIndex);
				src->add("attrDecoder.zw = uvec2(0);" _CRLF);
			}
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8 && attrib->nfa == 2 && attrib->isSigned == 0)
		{
			// seen in BotW
			if ((attrib->offset & 3) == 2 && LatteGPUState.glVendor == GLVENDOR_AMD && g_renderer->GetType() == RendererAPI::OpenGL)
			{
				// AMD workaround
				src->addFmt("attrDecoder.xy = floatBitsToUint(vec2(attrDataSem{}.zw));" _CRLF, attributeInputIndex);
				src->add("attrDecoder.zw = uvec2(0);" _CRLF);
			}
			else
			{
				src->addFmt("attrDecoder.xy = floatBitsToUint(vec2(attrDataSem{}.xy));" _CRLF, attributeInputIndex);
				src->add("attrDecoder.zw = uvec2(0);" _CRLF);
			}
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8 && attrib->nfa == 0 && attrib->isSigned != 0)
		{
			if ((attrib->offset & 3) == 2 && LatteGPUState.glVendor == GLVENDOR_AMD && g_renderer->GetType() == RendererAPI::OpenGL)
			{
				// AMD workaround
				src->addFmt("attrDecoder.xy = attrDataSem{}.zw;" _CRLF, attributeInputIndex);
				src->add("if( (attrDecoder.x&0x80) != 0 ) attrDecoder.x |= 0xFFFFFF00;" _CRLF);
				src->add("if( (attrDecoder.y&0x80) != 0 ) attrDecoder.y |= 0xFFFFFF00;" _CRLF);
				src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/127.0,-1.0));" _CRLF);
				src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/127.0,-1.0));" _CRLF);
				src->add("attrDecoder.zw = uvec2(0);" _CRLF);
			}
			else
			{
				src->addFmt("attrDecoder.xy = attrDataSem{}.xy;" _CRLF, attributeInputIndex);
				src->add("if( (attrDecoder.x&0x80) != 0 ) attrDecoder.x |= 0xFFFFFF00;" _CRLF);
				src->add("if( (attrDecoder.y&0x80) != 0 ) attrDecoder.y |= 0xFFFFFF00;" _CRLF);
				src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/127.0,-1.0));" _CRLF);
				src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/127.0,-1.0));" _CRLF);
				src->add("attrDecoder.zw = uvec2(0);" _CRLF);
			}
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8 && attrib->nfa == 1 && attrib->isSigned == 0)
		{
			if ((attrib->offset & 3) == 2 && LatteGPUState.glVendor == GLVENDOR_AMD && g_renderer->GetType() == RendererAPI::OpenGL)
			{
				// AMD workaround
				src->addFmt("attrDecoder.xyzw = uvec4(attrDataSem{}.zw,0,0);" _CRLF, attributeInputIndex);
			}
			else
			{
				src->addFmt("attrDecoder.xyzw = uvec4(attrDataSem{}.xy,0,0);" _CRLF, attributeInputIndex);
			}
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_8 && attrib->nfa == 0 && attrib->isSigned == 0 )
		{
			// seen in Pikmin 3
			src->addFmt("attrDecoder.x = floatBitsToUint(float(attrDataSem{}.x)/255.0);" _CRLF, attributeInputIndex);
			src->add("attrDecoder.yzw = uvec3(0);" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_8 && attrib->nfa == 1 && attrib->isSigned == 0 )
		{
			src->addFmt("attrDecoder.xyzw = uvec4(attrDataSem{}.x,0,0,0);" _CRLF, attributeInputIndex);
		}
		else
		{
			cemuLog_log(LogType::Force, "_emitAttributeDecodeGLSL(): Unsupported fmt {:02x} nfa {} signed {} endian {}\n", attrib->format, attrib->nfa, attrib->isSigned, attrib->endianSwap);
			cemu_assert_debug(false);
		}
	}
	else if( attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U16 )
	{
		if( attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16_FLOAT && attrib->nfa == 2 )
		{
			_readBigEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.xyzw = floatBitsToInt(vec4(unpackHalf2x16(attrDecoder.x|(attrDecoder.y<<16)),unpackHalf2x16(attrDecoder.z|(attrDecoder.w<<16))));" _CRLF);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16 && attrib->nfa == 0 && attrib->isSigned != 0)
		{
			_readBigEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.z&0x8000) != 0 ) attrDecoder.z |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.w&0x8000) != 0 ) attrDecoder.w |= 0xFFFF0000;" _CRLF);
			src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.z = floatBitsToUint(max(float(int(attrDecoder.z))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.w = floatBitsToUint(max(float(int(attrDecoder.w))/32767.0,-1.0));" _CRLF);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16 && attrib->nfa == 0 && attrib->isSigned == 0)
		{
			// seen in BotW
			_readBigEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.x = floatBitsToUint(float(int(attrDecoder.x))/65535.0);" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(float(int(attrDecoder.y))/65535.0);" _CRLF);
			src->add("attrDecoder.z = floatBitsToUint(float(int(attrDecoder.z))/65535.0);" _CRLF);
			src->add("attrDecoder.w = floatBitsToUint(float(int(attrDecoder.w))/65535.0);" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16 && attrib->nfa == 2 && attrib->isSigned != 0 )
		{
			// seen in Minecraft Wii U Edition
			_readBigEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.z&0x8000) != 0 ) attrDecoder.z |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.w&0x8000) != 0 ) attrDecoder.w |= 0xFFFF0000;" _CRLF);
			src->add("attrDecoder.x = floatBitsToUint(float(int(attrDecoder.x)));" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(float(int(attrDecoder.y)));" _CRLF);
			src->add("attrDecoder.z = floatBitsToUint(float(int(attrDecoder.z)));" _CRLF);
			src->add("attrDecoder.w = floatBitsToUint(float(int(attrDecoder.w)));" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16 && attrib->nfa == 1 && attrib->isSigned != 0 )
		{
			// seen in Minecraft Wii U Edition
			_readBigEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.z&0x8000) != 0 ) attrDecoder.z |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.w&0x8000) != 0 ) attrDecoder.w |= 0xFFFF0000;" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16 && attrib->nfa == 1 && attrib->isSigned == 0 )
		{
			_readBigEndianAttributeU16x4(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16_FLOAT && attrib->nfa == 2 )
		{
			_readBigEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.xy = floatBitsToUint(unpackHalf2x16(attrDecoder.x|(attrDecoder.y<<16)));" _CRLF);
			src->add("attrDecoder.zw = uvec2(0);" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16 && attrib->nfa == 0 && attrib->isSigned == 0 )
		{
			_readBigEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.xy = floatBitsToUint(vec2(float(attrDecoder.x), float(attrDecoder.y))/65535.0);" _CRLF);
			src->add("attrDecoder.zw = uvec2(0);" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16 && attrib->nfa == 0 && attrib->isSigned != 0 )
		{
			_readBigEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("attrDecoder.x = floatBitsToUint(max(float(int(attrDecoder.x))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.y = floatBitsToUint(max(float(int(attrDecoder.y))/32767.0,-1.0));" _CRLF);
			src->add("attrDecoder.zw = uvec2(0);" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16 && attrib->nfa == 1 && attrib->isSigned == 0 )
		{
			_readBigEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16 && attrib->nfa == 1 && attrib->isSigned != 0 )
		{
			_readBigEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("attrDecoder.zw = uvec2(0);" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16 && attrib->nfa == 2 && attrib->isSigned == 0 )
		{
			_readBigEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.xy = floatBitsToUint(vec2(float(attrDecoder.x), float(attrDecoder.y)));" _CRLF);
			src->add("attrDecoder.zw = uvec2(0);" _CRLF);
		}
		else if( attrib->format == Latte::E_HWFMT::HWFMT_16_16 && attrib->nfa == 2 && attrib->isSigned != 0 )
		{
			_readBigEndianAttributeU16x2(shaderContext, src, attributeInputIndex);
			src->add("if( (attrDecoder.x&0x8000) != 0 ) attrDecoder.x |= 0xFFFF0000;" _CRLF);
			src->add("if( (attrDecoder.y&0x8000) != 0 ) attrDecoder.y |= 0xFFFF0000;" _CRLF);
			src->add("attrDecoder.xy = floatBitsToUint(vec2(float(int(attrDecoder.x)), float(int(attrDecoder.y))));" _CRLF);
			src->add("attrDecoder.zw = uvec2(0);" _CRLF);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16 && attrib->nfa == 1 && attrib->isSigned == 0)
		{
			_readBigEndianAttributeU16x1(shaderContext, src, attributeInputIndex);
		}
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16 && attrib->nfa == 0 && attrib->isSigned == 0)
		{
			// seen in CoD ghosts
			_readBigEndianAttributeU16x1(shaderContext, src, attributeInputIndex);
			src->add("attrDecoder.x = floatBitsToUint(float(int(attrDecoder.x))/65535.0);" _CRLF);
		}
		else
		{
			cemuLog_logDebug(LogType::Force, "_emitAttributeDecodeGLSL(): Unsupported fmt {:02x} nfa {} signed {} endian {}", attrib->format, attrib->nfa, attrib->isSigned, attrib->endianSwap);
		}
	}
	else
	{
		cemu_assert_debug(false);
	}
}

uint32 LatteDecompiler_PackStatelessAttrDecodeFlags(const LatteParsedFetchShaderAttribute* attrib)
{
	if (!attrib)
	{
		// missing attribute: validMask = 0, ds = (4,4,4,4) -> decodes to (0,0,0,0)
		return (4u << 13) | (4u << 16) | (4u << 19) | (4u << 22);
	}

	uint32 isIntOne = (attrib->nfa == 1) ? 1u : 0u;
	uint32 ds0 = attrib->ds[0] < 6 ? attrib->ds[0] : 4u;
	uint32 ds1 = attrib->ds[1] < 6 ? attrib->ds[1] : 4u;
	uint32 ds2 = attrib->ds[2] < 6 ? attrib->ds[2] : 4u;
	uint32 ds3 = attrib->ds[3] < 6 ? attrib->ds[3] : 4u;
	uint32 dsPacked = (ds0 << 13) | (ds1 << 16) | (ds2 << 19) | (ds3 << 22);

	if (attrib->attributeBufferIndex >= Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS)
	{
		// invalid buffer: decoded raw is 0, apply ds swizzle (so ds=5 still yields 1.0/1)
		return (isIntOne << 8) | dsPacked;
	}

	uint32 endian = 0; // 0=NONE, 1=SWAP_U16, 2=SWAP_U32, 3=SWAP_U32_8888
	uint32 mode = 0;   // 0=RAW32, 1=HALF16, 2=UNORM8, 3=SNORM8, 4=UNORM16, 5=SNORM16, 6=PACKED10, 7=INT_SCALE
	uint32 isSigned = attrib->isSigned != 0 ? 1u : 0u;
	uint32 is16bit = 0;
	uint32 isScaled = (attrib->nfa == 2) ? 1u : 0u;
	uint32 validMask = 0xF;

	switch (attrib->format)
	{
	case Latte::E_HWFMT::HWFMT_32_32_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32_32_32:
		validMask = 0xF; mode = 0;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U32) ? 2u : 0u;
		break;
	case Latte::E_HWFMT::HWFMT_32_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32_32:
		validMask = 0x7; mode = 0;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U32) ? 2u : 0u;
		break;
	case Latte::E_HWFMT::HWFMT_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32:
		validMask = 0x3; mode = 0;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U32) ? 2u : 0u;
		break;
	case Latte::E_HWFMT::HWFMT_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32:
		validMask = 0x1; mode = 0;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U32) ? 2u : 0u;
		break;
	case Latte::E_HWFMT::HWFMT_16_16_16_16_FLOAT:
		validMask = 0xF; mode = 1;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U16) ? 1u : 0u;
		break;
	case Latte::E_HWFMT::HWFMT_16_16_16_FLOAT:
		validMask = 0x7; mode = 1;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U16) ? 1u : 0u;
		break;
	case Latte::E_HWFMT::HWFMT_16_16_FLOAT:
		validMask = 0x3; mode = 1;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U16) ? 1u : 0u;
		break;
	case Latte::E_HWFMT::HWFMT_16_FLOAT:
		validMask = 0x1; mode = 1;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U16) ? 1u : 0u;
		break;
	case Latte::E_HWFMT::HWFMT_16_16_16_16:
	case Latte::E_HWFMT::HWFMT_16_16_16:
	case Latte::E_HWFMT::HWFMT_16_16:
	case Latte::E_HWFMT::HWFMT_16:
		if (attrib->format == Latte::E_HWFMT::HWFMT_16_16_16_16) validMask = 0xF;
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16_16_16) validMask = 0x7;
		else if (attrib->format == Latte::E_HWFMT::HWFMT_16_16) validMask = 0x3;
		else validMask = 0x1;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U16) ? 1u : 0u;
		is16bit = 1;
		if (attrib->nfa == 0)
			mode = isSigned ? 5u : 4u;
		else
			mode = 7u;
		break;
	case Latte::E_HWFMT::HWFMT_8_8_8_8:
	case Latte::E_HWFMT::HWFMT_8_8_8:
	case Latte::E_HWFMT::HWFMT_8_8:
	case Latte::E_HWFMT::HWFMT_8:
		if (attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8) validMask = 0xF;
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8_8) validMask = 0x7;
		else if (attrib->format == Latte::E_HWFMT::HWFMT_8_8) validMask = 0x3;
		else validMask = 0x1;
		endian = (attrib->format == Latte::E_HWFMT::HWFMT_8_8_8_8 && attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U32) ? 3u : 0u;
		is16bit = 0;
		if (attrib->nfa == 0)
			mode = isSigned ? 3u : 2u;
		else
			mode = 7u;
		break;
	case Latte::E_HWFMT::HWFMT_2_10_10_10:
		validMask = 0xF; mode = 6;
		endian = (attrib->endianSwap == LatteConst::VertexFetchEndianMode::SWAP_U32) ? 2u : 0u;
		break;
	default:
		cemuLog_logDebug(LogType::Force, "PackStatelessAttrDecodeFlags: Unsupported fmt {:02x} nfa {} signed {} endian {}", (uint32)attrib->format, attrib->nfa, attrib->isSigned, (uint32)attrib->endianSwap);
		validMask = 0;
		break;
	}

	return (endian) |
		(mode << 2) |
		(isSigned << 5) |
		(is16bit << 6) |
		(isScaled << 7) |
		(isIntOne << 8) |
		(validMask << 9) |
		dsPacked;
}

void LatteDecompiler_emitStatelessAttrDecodeHelperGLSL(StringBuf* src)
{
	src->add(
		"uint pickAttrChan(uvec4 d, uint oneVal, uint sel)" _CRLF
		"{" _CRLF
		"uint v01 = (sel == 0u) ? d.x : d.y;" _CRLF
		"uint v23 = (sel == 2u) ? d.z : d.w;" _CRLF
		"uint v03 = (sel < 2u) ? v01 : v23;" _CRLF
		"uint v45 = (sel == 4u) ? 0u : oneVal;" _CRLF
		"return (sel < 4u) ? v03 : v45;" _CRLF
		"}" _CRLF
		"uvec4 decodeAttrStateless(uvec4 raw, uint flags)" _CRLF
		"{" _CRLF
		"uint endian = flags & 3u;" _CRLF
		"uint mode = (flags >> 2u) & 7u;" _CRLF
		"bool isSigned = ((flags >> 5u) & 1u) != 0u;" _CRLF
		"bool is16bit = ((flags >> 6u) & 1u) != 0u;" _CRLF
		"bool isScaled = ((flags >> 7u) & 1u) != 0u;" _CRLF
		"uint oneVal = (((flags >> 8u) & 1u) != 0u) ? 1u : 0x3f800000u;" _CRLF
		"uint validMask = (flags >> 9u) & 0xFu;" _CRLF
		"uvec4 v16 = ((raw >> 8u) & 0xFFu) | ((raw & 0xFFu) << 8u);" _CRLF
		"uvec4 v32 = (raw >> 24u) | ((raw >> 8u) & 0xFF00u) | ((raw << 8u) & 0xFF0000u) | (raw << 24u);" _CRLF
		"uvec4 v = (endian == 0u) ? raw : ((endian == 1u) ? v16 : ((endian == 2u) ? v32 : raw.wzyx));" _CRLF
		"uvec4 rHalf = floatBitsToUint(vec4(unpackHalf2x16(v.x | (v.y << 16u)), unpackHalf2x16(v.z | (v.w << 16u))));" _CRLF
		"bool use16 = (mode == 4u) || (mode == 5u) || ((mode == 7u) && is16bit);" _CRLF
		"bool useSigned = (mode == 3u) || (mode == 5u) || ((mode == 7u) && isSigned);" _CRLF
		"ivec4 sExt = bitfieldExtract(ivec4(v), 0, use16 ? 16 : 8);" _CRLF
		"ivec4 iVal = useSigned ? sExt : ivec4(v);" _CRLF
		"vec4 fVal = useSigned ? vec4(sExt) : vec4(v);" _CRLF
		"float divScale = (mode == 2u) ? 255.0 : ((mode == 3u) ? 127.0 : ((mode == 4u) ? 65535.0 : ((mode == 5u) ? 32767.0 : 1.0)));" _CRLF
		"vec4 fNorm = (mode == 7u) ? fVal : max(fVal / divScale, vec4(-1.0));" _CRLF
		"uvec4 rIntScale = ((mode == 7u) && !isScaled) ? uvec4(iVal) : floatBitsToUint(fNorm);" _CRLF
		"uvec4 p10 = uvec4(v.x & 0x3FFu, (v.x >> 10u) & 0x3FFu, (v.x >> 20u) & 0x3FFu, (v.x >> 30u) & 3u);" _CRLF
		"ivec3 p10s = bitfieldExtract(ivec3(p10.xyz), 0, 10);" _CRLF
		"vec3 p10f = isSigned ? max(vec3(p10s) / 511.0, vec3(-1.0)) : (vec3(p10.xyz) / 1023.0);" _CRLF
		"uvec4 rP10 = floatBitsToUint(vec4(p10f, float(p10.w) * (1.0 / 3.0)));" _CRLF
		"uvec4 d = (mode == 0u) ? v : ((mode == 1u) ? rHalf : ((mode == 6u) ? rP10 : rIntScale));" _CRLF
		"d = uvec4(((validMask & 1u) != 0u) ? d.x : 0u, ((validMask & 2u) != 0u) ? d.y : 0u, ((validMask & 4u) != 0u) ? d.z : 0u, ((validMask & 8u) != 0u) ? d.w : 0u);" _CRLF
		"return uvec4(" _CRLF
		"pickAttrChan(d, oneVal, (flags >> 13u) & 7u)," _CRLF
		"pickAttrChan(d, oneVal, (flags >> 16u) & 7u)," _CRLF
		"pickAttrChan(d, oneVal, (flags >> 19u) & 7u)," _CRLF
		"pickAttrChan(d, oneVal, (flags >> 22u) & 7u));" _CRLF
		"}" _CRLF);
}


