#include "custom_overlay_vk_internal.h"

namespace CustomOverlay {
bool VulkanBackend::CreatePipeline(VkRenderPass renderPass) {
    HookLog("VulkanBackend::CreatePipeline - ENTRY, renderPass=0x%llx", (unsigned long long)renderPass);

    DeviceDispatch* disp = static_cast<DeviceDispatch*>(deviceDispatch);
    if (!disp) {
        HookLog("VulkanBackend::CreatePipeline - ERROR: deviceDispatch is null");
        return false;
    }

    if (!disp->fp_vkCreateGraphicsPipelines) {
        HookLog(
            "VulkanBackend::CreatePipeline - ERROR: "
            "fp_vkCreateGraphicsPipelines is null");
        return false;
    }

    if (!disp->fp_vkCreateShaderModule) {
        HookLog(
            "VulkanBackend::CreatePipeline - ERROR: fp_vkCreateShaderModule is "
            "null");
        return false;
    }

    if (pipelineLayout == VK_NULL_HANDLE) {
        HookLog("VulkanBackend::CreatePipeline - ERROR: pipelineLayout is null");
        return false;
    }

    if (renderPass == VK_NULL_HANDLE) {
        HookLog("VulkanBackend::CreatePipeline - ERROR: renderPass is null");
        return false;
    }

    HookLog(
        "VulkanBackend::CreatePipeline - All prerequisites valid, creating "
        "shader modules...");

    // Create shader modules
    HookLog("VulkanBackend::CreatePipeline - Creating vertex shader module...");
    VkShaderModuleCreateInfo vertShaderInfo{};
    vertShaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vertShaderInfo.codeSize = sizeof(g_VertexShaderSpv);
    vertShaderInfo.pCode = g_VertexShaderSpv;

    VkShaderModule vertShaderModule = VK_NULL_HANDLE;
    VkResult result = disp->fp_vkCreateShaderModule(device, &vertShaderInfo, nullptr, &vertShaderModule);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create vertex shader module: %d", result);
        return false;
    }
    HookLog("VulkanBackend::CreatePipeline - Vertex shader module created");

    HookLog("VulkanBackend::CreatePipeline - Creating fragment shader module...");
    VkShaderModule fragShaderModule = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo fragShaderInfo{};
    fragShaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    fragShaderInfo.codeSize = sizeof(g_FragmentShaderSpv);
    fragShaderInfo.pCode = g_FragmentShaderSpv;

    result = disp->fp_vkCreateShaderModule(device, &fragShaderInfo, nullptr, &fragShaderModule);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create fragment shader module: %d", result);
        disp->fp_vkDestroyShaderModule(device, vertShaderModule, nullptr);
        return false;
    }
    HookLog("VulkanBackend::CreatePipeline - Fragment shader module created");

    HookLog(
        "VulkanBackend::CreatePipeline - Creating solid fragment shader "
        "module...");
    VkShaderModule fragShaderSolidModule = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo fragSolidInfo{};
    fragSolidInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    fragSolidInfo.codeSize = sizeof(g_FragmentShaderSolidSpv);
    fragSolidInfo.pCode = g_FragmentShaderSolidSpv;

    result = disp->fp_vkCreateShaderModule(device, &fragSolidInfo, nullptr, &fragShaderSolidModule);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create solid fragment shader module: %d", result);
        disp->fp_vkDestroyShaderModule(device, vertShaderModule, nullptr);
        disp->fp_vkDestroyShaderModule(device, fragShaderModule, nullptr);
        return false;
    }
    HookLog("VulkanBackend::CreatePipeline - Solid fragment shader module created");

    HookLog("VulkanBackend::CreatePipeline - Setting up pipeline stages...");
    // Pipeline stages - MUST zero-initialize all structures
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    VkPipelineShaderStageCreateInfo vertStage = {};
    vertStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    vertStage.stage = VK_SHADER_STAGE_VERTEX_BIT;
    vertStage.module = vertShaderModule;
    vertStage.pName = "main";

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    VkPipelineShaderStageCreateInfo fragStage = {};
    fragStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    fragStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    fragStage.module = fragShaderModule;
    fragStage.pName = "main";

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    VkPipelineShaderStageCreateInfo fragSolidStage = {};
    fragSolidStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    fragSolidStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    fragSolidStage.module = fragShaderSolidModule;
    fragSolidStage.pName = "main";

    // Vertex input
    VkVertexInputBindingDescription bindingDesc = {};
    bindingDesc.binding = 0;
    bindingDesc.stride = sizeof(DrawVertex);
    bindingDesc.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attributeDescs[3] = {};
    // Position (vec2)
    attributeDescs[0].binding = 0;
    attributeDescs[0].location = 0;
    attributeDescs[0].format = VK_FORMAT_R32G32_SFLOAT;
    attributeDescs[0].offset = offsetof(DrawVertex, x);
    // TexCoord (vec2)
    attributeDescs[1].binding = 0;
    attributeDescs[1].location = 1;
    attributeDescs[1].format = VK_FORMAT_R32G32_SFLOAT;
    attributeDescs[1].offset = offsetof(DrawVertex, u);
    // Color (uint32 packed RGBA)
    attributeDescs[2].binding = 0;
    attributeDescs[2].location = 2;
    attributeDescs[2].format = VK_FORMAT_R8G8B8A8_UNORM;
    attributeDescs[2].offset = offsetof(DrawVertex, color);

    VkPipelineVertexInputStateCreateInfo vertexInputInfo = {};
    vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInputInfo.vertexBindingDescriptionCount = 1;
    vertexInputInfo.pVertexBindingDescriptions = &bindingDesc;
    vertexInputInfo.vertexAttributeDescriptionCount = 3;
    vertexInputInfo.pVertexAttributeDescriptions = attributeDescs;

    // Input assembly
    VkPipelineInputAssemblyStateCreateInfo inputAssembly = {};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    inputAssembly.primitiveRestartEnable = VK_FALSE;

    // Viewport and scissor (dynamic)
    VkPipelineViewportStateCreateInfo viewportState = {};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    // Rasterizer
    VkPipelineRasterizationStateCreateInfo rasterizer = {};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.depthClampEnable = VK_FALSE;
    rasterizer.rasterizerDiscardEnable = VK_FALSE;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.lineWidth = 1.0f;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_CLOCKWISE;


    // Multisampling
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    VkPipelineMultisampleStateCreateInfo multisampling = {};
    multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampling.sampleShadingEnable = VK_FALSE;
    multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // Depth stencil state (disabled for overlay)
    VkPipelineDepthStencilStateCreateInfo depthStencil = {};
    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencil.depthTestEnable = VK_FALSE;
    depthStencil.depthWriteEnable = VK_FALSE;
    depthStencil.depthBoundsTestEnable = VK_FALSE;
    depthStencil.stencilTestEnable = VK_FALSE;

    // Blend state (alpha blending)
    VkPipelineColorBlendAttachmentState colorBlendAttachment = {};
    colorBlendAttachment.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    colorBlendAttachment.blendEnable = VK_TRUE;
    colorBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    colorBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    colorBlendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
    colorBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    colorBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    colorBlendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;

    VkPipelineColorBlendStateCreateInfo colorBlending = {};
    colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlending.logicOpEnable = VK_FALSE;
    colorBlending.attachmentCount = 1;
    colorBlending.pAttachments = &colorBlendAttachment;

    // Dynamic state
    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState = {};
    dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    // Create textured pipeline
    VkGraphicsPipelineCreateInfo pipelineInfo = {};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.stageCount = 2;
    pipelineInfo.pVertexInputState = &vertexInputInfo;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &rasterizer;
    pipelineInfo.pMultisampleState = &multisampling;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pColorBlendState = &colorBlending;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.layout = pipelineLayout;
    pipelineInfo.renderPass = renderPass;
    pipelineInfo.subpass = 0;
    pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;
    pipelineInfo.basePipelineIndex = -1;

    // Set fragment stage for textured pipeline
    VkPipelineShaderStageCreateInfo texturedStages[] = {vertStage, fragStage};
    pipelineInfo.pStages = texturedStages;

    HookLog("VulkanBackend::CreatePipeline - About to create textured pipeline...");
    HookLog(
        "VulkanBackend::CreatePipeline - device=%p, pipelineLayout=0x%llx, "
        "renderPass=0x%llx",
        device, (unsigned long long)pipelineLayout, (unsigned long long)renderPass);

    // Validate all pipeline info pointers
    HookLog("VulkanBackend::CreatePipeline - Validating pipeline info...");
    HookLog("  pStages=%p (stageCount=%d)", pipelineInfo.pStages, pipelineInfo.stageCount);
    HookLog("  pVertexInputState=%p", pipelineInfo.pVertexInputState);
    HookLog("  pInputAssemblyState=%p", pipelineInfo.pInputAssemblyState);
    HookLog("  pViewportState=%p", pipelineInfo.pViewportState);
    HookLog("  pRasterizationState=%p", pipelineInfo.pRasterizationState);
    HookLog("  pMultisampleState=%p", pipelineInfo.pMultisampleState);
    HookLog("  pColorBlendState=%p", pipelineInfo.pColorBlendState);
    HookLog("  pDynamicState=%p", pipelineInfo.pDynamicState);
    HookLog("  layout=0x%llx", (unsigned long long)pipelineInfo.layout);
    HookLog("  renderPass=0x%llx", (unsigned long long)pipelineInfo.renderPass);

    // Check if shader modules are valid
    VkShaderModule vertMod = pipelineInfo.pStages[0].module;
    VkShaderModule fragMod = pipelineInfo.pStages[1].module;
    HookLog("  Vertex shader module=0x%llx, name=%s", (unsigned long long)vertMod, pipelineInfo.pStages[0].pName);
    HookLog("  Fragment shader module=0x%llx, name=%s", (unsigned long long)fragMod, pipelineInfo.pStages[1].pName);

    HookLog("VulkanBackend::CreatePipeline - Calling vkCreateGraphicsPipelines...");
    result = disp->fp_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
    HookLog("VulkanBackend::CreatePipeline - vkCreateGraphicsPipelines returned %d", result);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create textured pipeline: %d", result);
        disp->fp_vkDestroyShaderModule(device, vertShaderModule, nullptr);
        disp->fp_vkDestroyShaderModule(device, fragShaderModule, nullptr);
        disp->fp_vkDestroyShaderModule(device, fragShaderSolidModule, nullptr);
        return false;
    }
    HookLog("VulkanBackend::CreatePipeline - Textured pipeline created successfully");

    // Create solid pipeline
    VkPipelineShaderStageCreateInfo solidStages[] = {vertStage, fragSolidStage};
    pipelineInfo.pStages = solidStages;

    result = disp->fp_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipelineSolid);
    if (result != VK_SUCCESS) {
        HookLog("VulkanBackend: Failed to create solid pipeline: %d", result);
        // Textured pipeline was created successfully, just log the error
    }

    // Cleanup shader modules
    disp->fp_vkDestroyShaderModule(device, vertShaderModule, nullptr);
    disp->fp_vkDestroyShaderModule(device, fragShaderModule, nullptr);
    disp->fp_vkDestroyShaderModule(device, fragShaderSolidModule, nullptr);

    pipelineCreated = true;
    HookLog("VulkanBackend: Pipelines created successfully");
    return true;
}
}

namespace CustomOverlay {
bool VulkanBackend::CreatePipelineForRenderPass(VkRenderPass renderPass) {
    HookLog("VulkanBackend::CreatePipelineForRenderPass - ENTRY, renderPass=0x%llx", (unsigned long long)renderPass);

    if (!initialized) {
        HookLog("VulkanBackend::CreatePipelineForRenderPass - ERROR: not initialized");
        return false;
    }
    if (pipelineCreated && currentRenderPass == renderPass) {
        HookLog(
            "VulkanBackend::CreatePipelineForRenderPass - Pipeline already "
            "created for this render pass");
        return true;  // Already created for this render pass
    }

    // Destroy existing pipelines if any
    HookLog(
        "VulkanBackend::CreatePipelineForRenderPass - Destroying existing "
        "pipelines...");
    DeviceDispatch* disp = static_cast<DeviceDispatch*>(deviceDispatch);
    if (pipeline != VK_NULL_HANDLE && disp && disp->fp_vkDestroyPipeline) {
        disp->fp_vkDestroyPipeline(device, pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
    }
    if (pipelineSolid != VK_NULL_HANDLE && disp && disp->fp_vkDestroyPipeline) {
        disp->fp_vkDestroyPipeline(device, pipelineSolid, nullptr);
        pipelineSolid = VK_NULL_HANDLE;
    }

    currentRenderPass = renderPass;
    HookLog("VulkanBackend::CreatePipelineForRenderPass - Calling CreatePipeline...");
    bool result = CreatePipeline(renderPass);
    HookLog("VulkanBackend::CreatePipelineForRenderPass - CreatePipeline returned %d", result);
    return result;
}
}

namespace CustomOverlay {
bool VulkanBackend::CreateBuffers() {
    DeviceDispatch* disp = static_cast<DeviceDispatch*>(deviceDispatch);
    if (!disp || !disp->fp_vkCreateBuffer || !disp->fp_vkAllocateMemory || !disp->fp_vkMapMemory)
        return false;

    for (int i = 0; i < kFramePoolSize; i++) {
        // Vertex buffer (1MB)
        vertexBufferSize[i] = 1024 * 1024;
        VkBufferCreateInfo vbInfo{};
        vbInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        vbInfo.size = vertexBufferSize[i];
        vbInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        vbInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VkResult result = disp->fp_vkCreateBuffer(device, &vbInfo, nullptr, &vertexBuffer[i]);
        if (result != VK_SUCCESS) {
            HookLog("VulkanBackend: Failed to create vertex buffer[%d]: %d", i, result);
            return false;
        }

        VkMemoryRequirements vbMemReqs;
        disp->fp_vkGetBufferMemoryRequirements(device, vertexBuffer[i], &vbMemReqs);

        uint32_t vbMemType = FindMemoryType(vbMemReqs.memoryTypeBits,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (vbMemType == UINT32_MAX) {
            HookLog("VulkanBackend: Failed to find memory type for vertex buffer");
            return false;
        }

        VkMemoryAllocateInfo vbAllocInfo{};
        vbAllocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        vbAllocInfo.allocationSize = vbMemReqs.size;
        vbAllocInfo.memoryTypeIndex = vbMemType;

        result = disp->fp_vkAllocateMemory(device, &vbAllocInfo, nullptr, &vertexMemory[i]);
        if (result != VK_SUCCESS) {
            HookLog("VulkanBackend: Failed to allocate vertex buffer memory[%d]: %d", i, result);
            return false;
        }

        disp->fp_vkBindBufferMemory(device, vertexBuffer[i], vertexMemory[i], 0);
        disp->fp_vkMapMemory(device, vertexMemory[i], 0, vertexBufferSize[i], 0, &vertexBufferPtr[i]);

        // Index buffer (256KB)
        indexBufferSize[i] = 256 * 1024;
        VkBufferCreateInfo ibInfo{};
        ibInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ibInfo.size = indexBufferSize[i];
        ibInfo.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        ibInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        result = disp->fp_vkCreateBuffer(device, &ibInfo, nullptr, &indexBuffer[i]);
        if (result != VK_SUCCESS) {
            HookLog("VulkanBackend: Failed to create index buffer[%d]: %d", i, result);
            return false;
        }

        VkMemoryRequirements ibMemReqs;
        disp->fp_vkGetBufferMemoryRequirements(device, indexBuffer[i], &ibMemReqs);

        uint32_t ibMemType = FindMemoryType(ibMemReqs.memoryTypeBits,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (ibMemType == UINT32_MAX) {
            HookLog("VulkanBackend: Failed to find memory type for index buffer");
            return false;
        }

        VkMemoryAllocateInfo ibAllocInfo{};
        ibAllocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ibAllocInfo.allocationSize = ibMemReqs.size;
        ibAllocInfo.memoryTypeIndex = ibMemType;

        result = disp->fp_vkAllocateMemory(device, &ibAllocInfo, nullptr, &indexMemory[i]);
        if (result != VK_SUCCESS) {
            HookLog("VulkanBackend: Failed to allocate index buffer memory[%d]: %d", i, result);
            return false;
        }

        disp->fp_vkBindBufferMemory(device, indexBuffer[i], indexMemory[i], 0);
        disp->fp_vkMapMemory(device, indexMemory[i], 0, indexBufferSize[i], 0, &indexBufferPtr[i]);
    }

    return true;
}
}
