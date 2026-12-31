#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/CachedFBOVk.h"

void CachedFBOVk::CreateRenderPass()
{
	VKRObjectRenderPass::AttachmentInfo_t attachmentInfo;

	for (int i = 0; i < 8; ++i)
	{
		auto& buffer = colorBuffer[i];
		auto textureViewVk = (LatteTextureViewVk*)buffer.texture;
		if (!textureViewVk)
		{
			attachmentInfo.colorAttachment[i].viewObj = nullptr;
			continue;
		}
		// setup color attachment
		auto viewObj = textureViewVk->GetIdentityView();
		attachmentInfo.colorAttachment[i].viewObj = viewObj;
		attachmentInfo.colorAttachment[i].format = textureViewVk->GetFormat();
	}

	// setup depth attachment
	if (depthBuffer.texture)
	{
		LatteTextureViewVk* depthTexVk = static_cast<LatteTextureViewVk*>(depthBuffer.texture);
		auto depthBufferViewObj = depthTexVk->GetIdentityView();
		attachmentInfo.depthAttachment.viewObj = depthBufferViewObj;
		attachmentInfo.depthAttachment.format = depthTexVk->GetFormat();
		attachmentInfo.depthAttachment.hasStencil = depthTexVk->baseTexture->hasStencil;
	}
	else
	{
		// no depth attachment
		attachmentInfo.depthAttachment.viewObj = nullptr;
	}

	const bool useDynamicRendering = VulkanRenderer::GetInstance()->UseDynamicRendering();
	m_vkrObjRenderPass = new VKRObjectRenderPass(attachmentInfo, Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS, !useDynamicRendering);
	if (useDynamicRendering)
	{
		// Hold attachment view references so flagForCurrentCommandBuffer() keeps image views alive without a VkFramebuffer.
		for (int i = 0; i < 8; ++i)
		{
			if (attachmentInfo.colorAttachment[i].viewObj)
				m_vkrObjRenderPass->addRef(attachmentInfo.colorAttachment[i].viewObj);
		}
		if (attachmentInfo.depthAttachment.viewObj)
			m_vkrObjRenderPass->addRef(attachmentInfo.depthAttachment.viewObj);
	}
}

CachedFBOVk::~CachedFBOVk()
{
	while (!m_usedByPipelines.empty())
		delete m_usedByPipelines[0];
	auto vkr = VulkanRenderer::GetInstance();
	if (m_vkrObjFramebuffer)
	{
		vkr->ReleaseDestructibleObject(m_vkrObjFramebuffer);
		m_vkrObjFramebuffer = nullptr;
	}
	if (m_vkrObjRenderPass)
	{
		vkr->ReleaseDestructibleObject(m_vkrObjRenderPass);
		m_vkrObjRenderPass = nullptr;
	}
}

VKRObjectTextureView* CachedFBOVk::GetColorBufferImageView(uint32 index)
{
	cemu_assert(index < 8);
	auto& cb = colorBuffer[index];
	auto textureViewVk = (LatteTextureViewVk*)cb.texture;
	if (!textureViewVk)
		return nullptr;
	auto viewDim = textureViewVk->dim;
	if (viewDim == Latte::E_DIM::DIM_3D)
		viewDim = Latte::E_DIM::DIM_2D; // bind 3D texture slices as 2D images
	return textureViewVk->GetIdentityView();
}

VKRObjectTextureView* CachedFBOVk::GetDepthStencilBufferImageView(bool& hasStencil)
{
	hasStencil = false;
	auto textureViewVk = (LatteTextureViewVk*)depthBuffer.texture;
	if (!textureViewVk)
		return nullptr;
	cemu_assert_debug(textureViewVk->numMip == 1);
	hasStencil = textureViewVk->baseTexture->hasStencil;
	return textureViewVk->GetIdentityView();
}

void CachedFBOVk::CreateFramebuffer()
{
	m_extend = { (uint32)m_size.x, (uint32)m_size.y };
	if (VulkanRenderer::GetInstance()->UseDynamicRendering())
		return;

	std::array<VKRObjectTextureView*, 9> imageViews{};
	int imageViewIndex = 0;
	for (uint32 i = 0; i < 8; ++i)
	{
		VKRObjectTextureView* cbView = GetColorBufferImageView(i);
		if (!cbView)
			continue;
		imageViews[imageViewIndex++] = cbView;
	}

	bool hasStencil = false;
	VKRObjectTextureView* depthStencilView = GetDepthStencilBufferImageView(hasStencil);
	if (depthStencilView)
		imageViews[imageViewIndex++] = depthStencilView;

	cemu_assert_debug(imageViewIndex < 9);

	m_vkrObjFramebuffer = new VKRObjectFramebuffer(m_vkrObjRenderPass, std::span<VKRObjectTextureView*>(imageViews.data(), imageViewIndex), m_size);

	m_extend = { (uint32)m_size.x, (uint32)m_size.y };
}


void CachedFBOVk::InitDynamicRenderingData()
{
	// init struct for KHR_dynamic_rendering
	for (int i = 0; i < 8; ++i)
	{
		m_vkColorAttachments[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
		m_vkColorAttachments[i].pNext = nullptr;
		m_vkColorAttachments[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

		m_vkColorAttachments[i].resolveMode = VK_RESOLVE_MODE_NONE;
		m_vkColorAttachments[i].resolveImageView = VK_NULL_HANDLE;
		m_vkColorAttachments[i].resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		m_vkColorAttachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		m_vkColorAttachments[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		m_vkColorAttachments[i].clearValue = {};

		VKRObjectTextureView* cbView = GetColorBufferImageView(i);

		auto& buffer = colorBuffer[i];
		if (!cbView)
		{
			m_vkColorAttachments[i].imageView = VK_NULL_HANDLE;
			continue;
		}
		else
		{
			m_vkColorAttachments[i].imageLayout = static_cast<LatteTextureVk*>(buffer.texture->baseTexture)->GetDefaultLayout();
			m_vkColorAttachments[i].imageView = cbView->m_textureImageView;
		}
	}

	m_vkRenderingInfo.pColorAttachments = m_vkColorAttachments;
	m_vkRenderingInfo.colorAttachmentCount = 8;
	// trim the color attachment list if tail entries are not set
	while (m_vkRenderingInfo.colorAttachmentCount > 0)
	{
		if (m_vkColorAttachments[m_vkRenderingInfo.colorAttachmentCount - 1].imageView)
			break;
		m_vkRenderingInfo.colorAttachmentCount--;
	}

	// initially set both stencil and depth attachment to an empty default
	m_vkDepthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
	m_vkDepthAttachment.pNext = nullptr;
	m_vkDepthAttachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
	m_vkDepthAttachment.resolveMode = VK_RESOLVE_MODE_NONE;
	m_vkDepthAttachment.resolveImageView = VK_NULL_HANDLE;
	m_vkDepthAttachment.resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	m_vkDepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	m_vkDepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	m_vkDepthAttachment.clearValue = {};

	m_vkStencilAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
	m_vkStencilAttachment.pNext = nullptr;
	m_vkStencilAttachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
	m_vkStencilAttachment.resolveMode = VK_RESOLVE_MODE_NONE;
	m_vkStencilAttachment.resolveImageView = VK_NULL_HANDLE;
	m_vkStencilAttachment.resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	m_vkStencilAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	m_vkStencilAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	m_vkStencilAttachment.clearValue = {};

	m_vkRenderingInfo.pDepthAttachment = nullptr;
	m_vkRenderingInfo.pStencilAttachment = nullptr;

	bool hasStencil = false;
	VKRObjectTextureView* depthStencilView = GetDepthStencilBufferImageView(hasStencil);

	// setup depth and stencil attachment
	if (depthStencilView)
	{
		auto depthTexVk = static_cast<LatteTextureVk*>(depthBuffer.texture->baseTexture);
		m_vkDepthAttachment.imageLayout = depthTexVk->GetDefaultLayout();
		m_vkStencilAttachment.imageLayout = depthTexVk->GetDefaultLayout();
		m_vkDepthAttachment.imageView = depthStencilView->m_textureImageView;
		m_vkDepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		m_vkDepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		m_vkRenderingInfo.pDepthAttachment = &m_vkDepthAttachment;
		if (hasStencil)
		{
			m_vkStencilAttachment.imageView = depthStencilView->m_textureImageView;
			m_vkStencilAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
			m_vkStencilAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			m_vkRenderingInfo.pStencilAttachment = &m_vkStencilAttachment;
		}
	}

	m_vkRenderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR;
	m_vkRenderingInfo.pNext = nullptr;
	m_vkRenderingInfo.flags = 0;
	m_vkRenderingInfo.renderArea.offset = { 0, 0 };
	m_vkRenderingInfo.renderArea.extent = m_extend;
	m_vkRenderingInfo.viewMask = 0; // multiview disabled
	m_vkRenderingInfo.layerCount = 1;
}

static uint32 s_selfDependencyCheckIndex = 1;

CachedFBOVk::RendertargetSelfDependencyMask CachedFBOVk::CheckForSelfDependency(VkDescriptorSetInfo* vsDS, VkDescriptorSetInfo* gsDS, VkDescriptorSetInfo* psDS) const
{
	s_selfDependencyCheckIndex++;
	const uint32 curColIndex = s_selfDependencyCheckIndex;
	for (auto& colorAttachment : colorBuffer)
	{
		if (colorAttachment.texture)
		{
			LatteTextureVk* vkTex = static_cast<LatteTextureVk*>(colorAttachment.texture->baseTexture);
			vkTex->m_selfDependencyCheckIndex = curColIndex;
			vkTex->m_selfDependencyCheckAspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		}
	}
	if (depthBuffer.texture)
	{
		LatteTextureVk* vkTex = static_cast<LatteTextureVk*>(depthBuffer.texture->baseTexture);
		vkTex->m_selfDependencyCheckIndex = curColIndex;
		vkTex->m_selfDependencyCheckAspectMask = depthBuffer.hasStencil ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT): VK_IMAGE_ASPECT_DEPTH_BIT;
	}

	auto getSelfDependencyMask = [curColIndex](VkDescriptorSetInfo* ds) -> VkImageAspectFlags
	{
		VkImageAspectFlags aspectMask = 0;
		if (!ds)
			return aspectMask;
		for (auto& itr : ds->list_fboCandidates)
		{
			if (itr->m_selfDependencyCheckIndex == curColIndex)
				aspectMask |= itr->m_selfDependencyCheckAspectMask;
		}
		return aspectMask;
	};

	RendertargetSelfDependencyMask selfDepInfo{};
	VkImageAspectFlags vertexAspectFlags = getSelfDependencyMask(vsDS);
	VkImageAspectFlags geometryAspectFlags = getSelfDependencyMask(gsDS);
	VkImageAspectFlags pixelAspectFlags = getSelfDependencyMask(psDS);
	selfDepInfo.aspectMaskFlags = vertexAspectFlags | geometryAspectFlags | pixelAspectFlags;
	selfDepInfo.hasNonPixelSelfDependency = (vertexAspectFlags | geometryAspectFlags) != 0;
	return selfDepInfo;
}

void CachedFBOVk::PrepareUninitializedAttachments(VulkanRenderer* vkr)
{
	if (!vkr)
		return;
	for (int i = 0; i < 8; ++i)
	{
		LatteTextureView* view = colorBuffer[i].texture;
		if (!view || !view->baseTexture)
			continue;
		auto* texVk = static_cast<LatteTextureVk*>(view->baseTexture);
		if (texVk->isDepth || texVk->IsCompressedFormat())
			continue;
		const uint32 mipCount = texVk->GetLayoutMipCount();
		const uint32 maxLayer = std::min(texVk->GetLayoutDepthCount(), texVk->GetVkArrayLayerCount());
		if (mipCount == 0 || maxLayer == 0)
			continue;
		const uint32 mip = std::min<uint32>(static_cast<uint32>(std::max<sint32>(0, view->firstMip)), mipCount - 1u);
		if (texVk->Is3DTexture())
		{
			VkImageSubresource subresource{};
			subresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			subresource.mipLevel = mip;
			subresource.arrayLayer = 0u;
			if (texVk->GetImageLayout(subresource) == VK_IMAGE_LAYOUT_UNDEFINED)
				vkr->ClearColorImageMipToZero(texVk, mip);
			continue;
		}
		const uint32 firstSlice = std::min<uint32>(static_cast<uint32>(std::max<sint32>(0, view->firstSlice)), maxLayer - 1u);
		const uint32 sliceCount = std::clamp<uint32>(static_cast<uint32>(std::max<sint32>(1, view->numSlice)), 1u, maxLayer - firstSlice);
		static constexpr VkClearColorValue kZeroColor = { { 0.0f, 0.0f, 0.0f, 0.0f } };
		for (uint32 layerOffset = 0; layerOffset < sliceCount; ++layerOffset)
		{
			const uint32 slice = firstSlice + layerOffset;
			VkImageSubresource subresource{};
			subresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			subresource.mipLevel = mip;
			subresource.arrayLayer = slice;
			if (texVk->GetImageLayout(subresource) == VK_IMAGE_LAYOUT_UNDEFINED)
				vkr->ClearColorImage(texVk, slice, mip, kZeroColor, texVk->GetDefaultLayout());
		}
	}
	if (depthBuffer.texture && depthBuffer.texture->baseTexture)
	{
		LatteTextureView* view = depthBuffer.texture;
		auto* depthTexVk = static_cast<LatteTextureVk*>(view->baseTexture);
		if (depthTexVk->isDepth && !depthTexVk->Is3DTexture())
		{
			const uint32 mipCount = depthTexVk->GetLayoutMipCount();
			const uint32 maxLayer = std::min(depthTexVk->GetLayoutDepthCount(), depthTexVk->GetVkArrayLayerCount());
			if (mipCount > 0 && maxLayer > 0)
			{
				const uint32 mip = std::min<uint32>(static_cast<uint32>(std::max<sint32>(0, view->firstMip)), mipCount - 1u);
				const uint32 firstSlice = std::min<uint32>(static_cast<uint32>(std::max<sint32>(0, view->firstSlice)), maxLayer - 1u);
				const uint32 sliceCount = std::clamp<uint32>(static_cast<uint32>(std::max<sint32>(1, view->numSlice)), 1u, maxLayer - firstSlice);
				for (uint32 layerOffset = 0; layerOffset < sliceCount; ++layerOffset)
				{
					const uint32 slice = firstSlice + layerOffset;
					VkImageSubresource subresource{};
					subresource.aspectMask = depthTexVk->GetImageAspect();
					subresource.mipLevel = mip;
					subresource.arrayLayer = slice;
					if (depthTexVk->GetImageLayout(subresource) == VK_IMAGE_LAYOUT_UNDEFINED)
						vkr->texture_clearDepthSlice(depthTexVk, slice, mip, true, depthTexVk->hasStencil, 0.0f, 0);
				}
			}
		}
	}
}
