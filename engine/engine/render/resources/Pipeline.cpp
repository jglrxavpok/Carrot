//
// Created by jglrxavpok on 01/12/2020.
//

#include <engine/constants.h>
#include "Pipeline.h"

#include <ShaderCompiler.h>
#include <core/data/ShaderMetadata.h>

#include "engine/render/CameraBufferObject.h"
#include "engine/render/resources/Buffer.h"
#include <rapidjson/document.h>
#include "core/io/IO.h"
#include "engine/render/GBufferDrawData.h"
#include "Vertex.h"
#include "engine/render/MaterialSystem.h"
#include "Mesh.h"
#include <core/io/Logging.hpp>
#include <core/utils/Lookup.hpp>
#include <engine/utils/Profiling.h>
#include <engine/Engine.h>
#include <engine/render/VulkanRenderer.h>
#include <engine/render/shaders/Specialization.h>

#include "ResourceAllocator.h"

static Carrot::Lookup PolygonModes = std::array {
        Carrot::LookupEntry<vk::PolygonMode>(vk::PolygonMode::eFill, "fill"),
        Carrot::LookupEntry<vk::PolygonMode>(vk::PolygonMode::eLine, "wireframe"),
        Carrot::LookupEntry<vk::PolygonMode>(vk::PolygonMode::eFill, "point_cloud"),
};

static Carrot::Lookup DescriptorSetType = std::array {
        Carrot::LookupEntry<Carrot::PipelineDescription::DescriptorSet::Type>(Carrot::PipelineDescription::DescriptorSet::Type::Manual, "manual"),
        Carrot::LookupEntry<Carrot::PipelineDescription::DescriptorSet::Type>(Carrot::PipelineDescription::DescriptorSet::Type::Empty, "empty"),
        Carrot::LookupEntry<Carrot::PipelineDescription::DescriptorSet::Type>(Carrot::PipelineDescription::DescriptorSet::Type::Camera, "camera"),
        Carrot::LookupEntry<Carrot::PipelineDescription::DescriptorSet::Type>(Carrot::PipelineDescription::DescriptorSet::Type::Materials, "materials"),
        Carrot::LookupEntry<Carrot::PipelineDescription::DescriptorSet::Type>(Carrot::PipelineDescription::DescriptorSet::Type::Lights, "lights"),
        Carrot::LookupEntry<Carrot::PipelineDescription::DescriptorSet::Type>(Carrot::PipelineDescription::DescriptorSet::Type::Debug, "debug"),
        Carrot::LookupEntry<Carrot::PipelineDescription::DescriptorSet::Type>(Carrot::PipelineDescription::DescriptorSet::Type::Viewport, "viewport"),
        Carrot::LookupEntry<Carrot::PipelineDescription::DescriptorSet::Type>(Carrot::PipelineDescription::DescriptorSet::Type::PerDraw, "per_draw"),
};

Carrot::Pipeline::Pipeline(Carrot::VulkanDriver& driver, const Carrot::IO::Resource pipelineDescription):
    Carrot::Pipeline::Pipeline(driver, PipelineDescription(pipelineDescription)) {

}

Carrot::Pipeline::Pipeline(Carrot::VulkanDriver& driver, const PipelineDescription& description): driver(driver), description(description) {
    // create swapchain-agnostic template parts, these will never be changed during the entire lifetime of the Pipeline object
    if(description.type == PipelineType::Compute) {
        createComputeTemplate();
    } else if (description.type == PipelineType::Raytracing) {
        createRaytracingTemplate();
    } else {
        createGraphicsTemplate();
    }

    std::vector<Specialization> specializations{};

    for(const auto& [constantName, constantValue] : description.constants) {
        Carrot::Log::info("Specializing constant %s to value %lu", constantName.c_str(), constantValue);
        specializations.push_back(Specialization {
                .offset = static_cast<std::uint32_t>(specializations.size()*sizeof(uint32_t)),
                .size = sizeof(std::uint32_t),
                .constantID = static_cast<std::uint32_t>(specializations.size()), // TODO: Map name to index
        });
        commonPipelineTemplate.specializationData.push_back(static_cast<std::uint32_t>(constantValue));
    }

    uint32_t totalDataSize = 0;
    std::vector<vk::SpecializationMapEntry> entries{};
    for(const auto& spec : specializations) {
        entries.emplace_back(spec.convertToEntry());
        totalDataSize += spec.size;
    }
    commonPipelineTemplate.specializationEntries = entries;
    commonPipelineTemplate.specialization = {
            .mapEntryCount = static_cast<std::uint32_t>(commonPipelineTemplate.specializationEntries.size()),
            .pMapEntries = commonPipelineTemplate.specializationEntries.data(),
            .dataSize = totalDataSize,
            .pData = commonPipelineTemplate.specializationData.data(),
    };

    reloadShaders(false);
}

void Carrot::Pipeline::reloadShaders(bool needDeviceWait) {
    if(needDeviceWait) {
        WaitDeviceIdle();
    }
    vkPipelines.clear(); // flush existing pipelines
    stages->reload();

    std::vector<vk::DescriptorSetLayout> layouts{};
    descriptorSetLayouts.clear();
    descriptorSetLayouts.resize(description.setCount);
    for (std::uint32_t i = 0; i < description.setCount; ++i) {
        auto setIt = description.descriptorSets.find(i);
        if(setIt == description.descriptorSets.end()) {
            description.descriptorSets[i].setID = i;
            setIt = description.descriptorSets.find(i);
        }
        const auto& set = setIt->second;
        switch(set.type) {
            case PipelineDescription::DescriptorSet::Type::Manual: {
                descriptorSetLayouts[i] = stages->createDescriptorSetLayout(i, description.constants);
                layouts.push_back(*descriptorSetLayouts[i]);
            } break;

            default:
                descriptorSetLayouts[i].reset();
                layouts.push_back(getDescriptorSetLayout(i));
                break;
        }
    }

    std::vector<vk::PushConstantRange> pushConstants{};
    for(const auto& [stage, module] : stages->getModuleMap()) {
        module->addPushConstantInfo(stage, pushConstant);
    }
    if (hasPushConstant())
        pushConstants.push_back(pushConstant);

    vk::PipelineLayoutCreateInfo pipelineLayoutCreateInfo{
            .setLayoutCount = static_cast<std::uint32_t>(layouts.size()),
            .pSetLayouts = layouts.data(),
            .pushConstantRangeCount = static_cast<std::uint32_t>(pushConstants.size()),
            .pPushConstantRanges = pushConstants.data(),
    };

    layout = GetVulkanDevice().createPipelineLayoutUnique(pipelineLayoutCreateInfo, driver.getAllocationCallbacks());

    if(description.type == PipelineType::Compute) {
        auto shaderStages = stages->createPipelineShaderStages(&commonPipelineTemplate.specialization);
        verify(shaderStages.size() == 1, "Compute shaders can only have a single stage");
        computePipelineTemplate.shaderStageCreation = shaderStages[0];
        computePipelineTemplate.pipelineInfo = vk::ComputePipelineCreateInfo {
            .stage = computePipelineTemplate.shaderStageCreation,
            .layout = *layout
        };
    } else if (description.type == PipelineType::Raytracing) {
        raytracingPipelineTemplate.shaderStageCreation = stages->createPipelineShaderStages(&commonPipelineTemplate.specialization);
        raytracingPipelineTemplate.pipelineInfo.stageCount = static_cast<u32>(raytracingPipelineTemplate.shaderStageCreation.size());
        raytracingPipelineTemplate.pipelineInfo.pStages = raytracingPipelineTemplate.shaderStageCreation.data();
        raytracingPipelineTemplate.pipelineInfo.layout = *layout;
    } else {
        graphicsPipelineTemplate.shaderStageCreation = stages->createPipelineShaderStages(&commonPipelineTemplate.specialization);
        graphicsPipelineTemplate.pipelineInfo = vk::GraphicsPipelineCreateInfo {
            .stageCount = static_cast<std::uint32_t>(graphicsPipelineTemplate.shaderStageCreation.size()),
            .pStages = graphicsPipelineTemplate.shaderStageCreation.data(),

            .pVertexInputState = &graphicsPipelineTemplate.vertexInput,
            .pInputAssemblyState = &graphicsPipelineTemplate.inputAssembly,
            .pViewportState = &graphicsPipelineTemplate.viewportState,
            .pRasterizationState = &graphicsPipelineTemplate.rasterizer,
            .pMultisampleState = &graphicsPipelineTemplate.multisampling,
            .pDepthStencilState = &graphicsPipelineTemplate.depthStencil,
            .pColorBlendState = &graphicsPipelineTemplate.colorBlending,
            .pDynamicState = &graphicsPipelineTemplate.dynamicStateInfo,

            .layout = *layout,
            .renderPass = {}, // will be filled in getOrCreatePipelineForRenderPass
            .subpass = static_cast<std::uint32_t>(description.subpassIndex),
        };
    }

    recreateDescriptorPool(MAX_FRAMES_IN_FLIGHT);
}

void Carrot::Pipeline::createRaytracingTemplate() {
    Vector<Render::ShaderSource> sources;
    Vector<vk::ShaderStageFlagBits> stageTypes;
    Vector<std::string> entryPoints;

    u32 raygenShader = 0;
    u32 intersectionShader = VK_SHADER_UNUSED_KHR;
    u32 anyHitShader = VK_SHADER_UNUSED_KHR;
    u32 closestHitShader = VK_SHADER_UNUSED_KHR;
    u32 missShader = VK_SHADER_UNUSED_KHR;
    sources.emplaceBack(description.raygenerationShader);
    stageTypes.emplaceBack(vk::ShaderStageFlagBits::eRaygenKHR);
    entryPoints.emplaceBack("main");

    if (description.intersectionShader) {
        intersectionShader = sources.size();
        sources.emplaceBack(description.intersectionShader);
        stageTypes.emplaceBack(vk::ShaderStageFlagBits::eIntersectionKHR);
        entryPoints.emplaceBack("main");
    }

    if (description.anyHitShader) {
        anyHitShader = sources.size();
        sources.emplaceBack(description.anyHitShader);
        stageTypes.emplaceBack(vk::ShaderStageFlagBits::eAnyHitKHR);
        entryPoints.emplaceBack("main");
    }

    if (description.missShader) {
        missShader = sources.size();
        sources.emplaceBack(description.missShader);
        stageTypes.emplaceBack(vk::ShaderStageFlagBits::eMissKHR);
        entryPoints.emplaceBack("main");
    }

    if (description.closestHitShader) {
        closestHitShader = sources.size();
        sources.emplaceBack(description.closestHitShader);
        stageTypes.emplaceBack(vk::ShaderStageFlagBits::eClosestHitKHR);
        entryPoints.emplaceBack("main");
    }

    stages = std::make_unique<Carrot::ShaderStages>(
        std::move(sources),
        std::move(stageTypes),
        std::move(entryPoints)
    );

    // TODO: support user provided hit groups
    raytracingPipelineTemplate.groupCreation.resize(3);
    raytracingPipelineTemplate.groupCreation[0] = vk::RayTracingShaderGroupCreateInfoKHR {
        .type = vk::RayTracingShaderGroupTypeKHR::eGeneral,
        .generalShader = raygenShader,
        .closestHitShader = VK_SHADER_UNUSED_KHR,
        .anyHitShader = VK_SHADER_UNUSED_KHR,
        .intersectionShader = VK_SHADER_UNUSED_KHR,
    };

    raytracingPipelineTemplate.groupCreation[1] = vk::RayTracingShaderGroupCreateInfoKHR {
        .type = vk::RayTracingShaderGroupTypeKHR::eGeneral,
        .generalShader = missShader,
        .closestHitShader = VK_SHADER_UNUSED_KHR,
        .anyHitShader = VK_SHADER_UNUSED_KHR,
        .intersectionShader = VK_SHADER_UNUSED_KHR,
    };

    raytracingPipelineTemplate.groupCreation[2] = vk::RayTracingShaderGroupCreateInfoKHR {
        .type = vk::RayTracingShaderGroupTypeKHR::eProceduralHitGroup,
        .generalShader = VK_SHADER_UNUSED_KHR,
        .closestHitShader = closestHitShader,
        .anyHitShader = anyHitShader,
        .intersectionShader = intersectionShader,
    };
    raytracingPipelineTemplate.pipelineInfo.groupCount = static_cast<u32>(raytracingPipelineTemplate.groupCreation.size());
    raytracingPipelineTemplate.pipelineInfo.pGroups = raytracingPipelineTemplate.groupCreation.data();
}

void Carrot::Pipeline::createGraphicsTemplate() {
    if(description.meshShader) {
        verify(!description.vertexShader, "Pipelines with mesh shaders cannot use vertex shaders!");
        Vector sources {
            description.meshShader,
            description.fragmentShader
        };
        Vector stageList {
            vk::ShaderStageFlagBits::eMeshEXT,
            vk::ShaderStageFlagBits::eFragment
        };
        Vector<std::string> entryPoints {
            "main",
            "main",
        };
        if(description.taskShader) {
            sources.emplaceBack(description.taskShader);
            stageList.emplaceBack(vk::ShaderStageFlagBits::eTaskEXT);
            entryPoints.emplaceBack("main");
        }
        stages = std::make_unique<Carrot::ShaderStages>(
            sources,
            stageList,
            entryPoints
        );
    } else {
        stages = std::make_unique<Carrot::ShaderStages>(
                                                   Vector<Render::ShaderSource> {
                                                           description.vertexShader,
                                                           description.fragmentShader
                                                   },
                                                   Vector<vk::ShaderStageFlagBits> {
                                                           vk::ShaderStageFlagBits::eVertex,
                                                           vk::ShaderStageFlagBits::eFragment
                                                   },
                                                   Vector<std::string> {
                                                        "main",
                                                        "main",
                                                   }
        );

        graphicsPipelineTemplate.vertexBindingDescriptions = Carrot::getBindingDescriptions(description.vertexFormat);
        graphicsPipelineTemplate.vertexAttributes = Carrot::getAttributeDescriptions(description.vertexFormat);

        graphicsPipelineTemplate.vertexInput = {
            .vertexBindingDescriptionCount = static_cast<std::uint32_t>(graphicsPipelineTemplate.vertexBindingDescriptions.size()),
            .pVertexBindingDescriptions = graphicsPipelineTemplate.vertexBindingDescriptions.data(),

            .vertexAttributeDescriptionCount = static_cast<std::uint32_t>(graphicsPipelineTemplate.vertexAttributes.size()),
            .pVertexAttributeDescriptions = graphicsPipelineTemplate.vertexAttributes.data(),
        };

        graphicsPipelineTemplate.inputAssembly = {
            .topology = description.topology,
            .primitiveRestartEnable = false,
        };
    }

    graphicsPipelineTemplate.rasterizer = {
            // TODO: change for shadow maps
            .depthClampEnable = false,

            .rasterizerDiscardEnable = false,

            .polygonMode = description.polygonMode,

            .cullMode = description.cull ? vk::CullModeFlagBits::eFront : vk::CullModeFlagBits::eNone,
            .frontFace = vk::FrontFace::eClockwise,

            // TODO: change for shadow maps
            .depthBiasEnable = false,
            .depthBiasConstantFactor = 0.0f,
            .depthBiasClamp = 0.0f,
            .depthBiasSlopeFactor = 0.0f,

            .lineWidth = 1.0f,
    };

    graphicsPipelineTemplate.multisampling = {
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
            .sampleShadingEnable = false,
            .minSampleShading = 1.0f,
            .pSampleMask = nullptr,
            .alphaToCoverageEnable = false,
            .alphaToOneEnable = false,
    };
    graphicsPipelineTemplate.depthStencil = {
            .depthTestEnable = description.depthTest,
            .depthWriteEnable = description.depthWrite,
            .depthCompareOp = vk::CompareOp::eLessOrEqual,
            .stencilTestEnable = false,
    };

    // TODO: rework
    if(description.alphaBlending) {
        graphicsPipelineTemplate.colorBlendAttachments = {
                vk::PipelineColorBlendAttachmentState {
                        .blendEnable = true,
                        .srcColorBlendFactor = vk::BlendFactor::eSrcAlpha,
                        .dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
                        .colorBlendOp = vk::BlendOp::eAdd,
                        .srcAlphaBlendFactor = vk::BlendFactor::eOne,
                        .dstAlphaBlendFactor = vk::BlendFactor::eZero,
                        .alphaBlendOp = vk::BlendOp::eAdd,

                        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
                }
        };

        if(description.type == PipelineType::Particles || description.type == PipelineType::GBuffer) {
            // R32G32B32 position
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });
            // R32G32B32 normals+tangents
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });

            // R32 not blendable
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });

            // R32G32B32A32 entityID
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });

            // R32G32B32A32 metallic+roughness+velocity xy
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });

            // R32G32B32A32 emissive+velocity z
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });
        } else if(description.type == PipelineType::Denoising) {
            // R32G32B32A32 moments+history length
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });
            // R32G32B32A32 first spatially denoised image
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });
        } else if(description.type == PipelineType::UnlitGBuffer) {
            // no op
        }
    } else {
        graphicsPipelineTemplate.colorBlendAttachments = {
                static_cast<std::size_t>(description.type == PipelineType::Particles || description.type == PipelineType::GBuffer ? 6 : 1),
                vk::PipelineColorBlendAttachmentState {
                        .blendEnable = false,

                        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
                }
        };

        if(description.type == PipelineType::Denoising) {
            // R32G32B32 moments
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });

            // R32G32B32 first denoised texture
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });
        } else if(description.type == PipelineType::Lighting) {
            // reflections
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });
            // first bounce position
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });
            // first bounce normal
            graphicsPipelineTemplate.colorBlendAttachments.push_back(vk::PipelineColorBlendAttachmentState {
                    .blendEnable = false,

                    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
            });
        }
    }

    graphicsPipelineTemplate.colorBlending = vk::PipelineColorBlendStateCreateInfo {
            .logicOpEnable = false,
            .attachmentCount = static_cast<uint32_t>(graphicsPipelineTemplate.colorBlendAttachments.size()),
            .pAttachments = graphicsPipelineTemplate.colorBlendAttachments.data(),
    };

    graphicsPipelineTemplate.dynamicStateInfo = {
            .dynamicStateCount = 7,
            .pDynamicStates = graphicsPipelineTemplate.dynamicStates,
    };

    graphicsPipelineTemplate.viewport = vk::Viewport {
            .x = 0.0f,
            .y = 0.0f,
            .width = static_cast<float>(driver.getFinalRenderSize(GetEngine().getMainWindow()).width),
            .height = static_cast<float>(driver.getFinalRenderSize(GetEngine().getMainWindow()).height),

            .minDepth = -1.0f,
            .maxDepth = 1.0f,
    };

    graphicsPipelineTemplate.scissor = vk::Rect2D {
            .offset = {0,0},
            .extent = {
                    .width = driver.getFinalRenderSize(GetEngine().getMainWindow()).width,
                    .height = driver.getFinalRenderSize(GetEngine().getMainWindow()).height,
            }
    };

    graphicsPipelineTemplate.viewportState = vk::PipelineViewportStateCreateInfo {
            .viewportCount = 1,
            .pViewports = &graphicsPipelineTemplate.viewport,

            .scissorCount = 1,
            .pScissors = &graphicsPipelineTemplate.scissor,
    };
}

void Carrot::Pipeline::createComputeTemplate() {
    stages = std::make_unique<Carrot::ShaderStages>(
                                               Vector<Render::ShaderSource> {
                                                   description.computeShader
                                               },
                                               Vector<vk::ShaderStageFlagBits> {
                                                   vk::ShaderStageFlagBits::eCompute
                                               },
                                               Vector<std::string> {
                                                   "main"
                                               }
    );
}

bool Carrot::Pipeline::checkForReloadableShaders() {
    if(stages->shouldReload()) {
        reloadShaders(true);
        return true;
    }
    return false;
}

u32 Carrot::Pipeline::getGenerationNumber() const {
    return generationNumber;
}

bool Carrot::Pipeline::hasPushConstant() const {
    return pushConstant.size > 0;
}

vk::PushConstantRange Carrot::Pipeline::getMatchingPushConstantRange(vk::ShaderStageFlags stages) const {
    if (pushConstant.stageFlags & stages) {
        return pushConstant;
    }
    return {};
}

bool Carrot::Pipeline::hasBinding(u32 setID, u32 bindingID) const {
    auto iter = presentBindings.find(setID);
    if (iter != presentBindings.end()) {
        return iter->second.contains(bindingID);
    }
    return false;
}

// TODO: setBuffer & setImage that automatically use the proper descriptor type
void Carrot::Pipeline::setStorageBuffer(const Carrot::Render::Context& renderContext, const std::string& slotName, const Carrot::BufferView& buffer) {
    auto iter = description.descriptorReflection.find(slotName);
    if (iter != description.descriptorReflection.end()) {
        const ShaderCompiler::BindingSlot& slot = iter->second;
        verify(slot.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, Carrot::sprintf("Wrong function, expected VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, got %s", ShaderCompiler::DescriptorTypeNames.at(slot.type)));
        renderContext.renderer.bindBuffer(*this, renderContext, buffer, slot.setID, slot.bindingID);
    }
}

void Carrot::Pipeline::setStorageImage(const Carrot::Render::Context& renderContext, const std::string& slotName, const Carrot::Render::Texture& texture, vk::ImageAspectFlags aspect, vk::ImageViewType viewType, std::uint32_t arrayIndex, vk::ImageLayout textureLayout) {
    auto iter = description.descriptorReflection.find(slotName);
    if (iter != description.descriptorReflection.end()) {
        const ShaderCompiler::BindingSlot& slot = iter->second;
        verify(slot.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, Carrot::sprintf("Wrong function, expected VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, got %s", ShaderCompiler::DescriptorTypeNames.at(slot.type)));
        renderContext.renderer.bindStorageImage(*this, renderContext, texture, slot.setID, slot.bindingID, aspect, viewType, arrayIndex, textureLayout);
    }
}

void Carrot::Pipeline::setStorageImage(const Carrot::Render::Context& renderContext, const std::string& slotName, const Carrot::Render::Texture& texture, vk::ImageLayout textureLayout) {
    setStorageImage(renderContext, slotName, texture, vk::ImageAspectFlagBits::eColor, vk::ImageViewType::e2D, 0, textureLayout);
}

void Carrot::Pipeline::setSampledImage(const Carrot::Render::Context& renderContext, const std::string& slotName, const Carrot::Render::Texture& texture, vk::ImageLayout textureLayout) {
    setSampledImage(renderContext, slotName, texture, vk::ImageAspectFlagBits::eColor, vk::ImageViewType::e2D, 0, textureLayout);
}

void Carrot::Pipeline::setSampledImage(const Carrot::Render::Context& renderContext, const std::string& slotName, const Carrot::Render::Texture& texture, vk::ImageAspectFlags aspect, vk::ImageViewType viewType, std::uint32_t arrayIndex, vk::ImageLayout textureLayout) {
    auto iter = description.descriptorReflection.find(slotName);
    if (iter != description.descriptorReflection.end()) {
        const ShaderCompiler::BindingSlot& slot = iter->second;
        verify(slot.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, Carrot::sprintf("Wrong function, expected VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, got %s", ShaderCompiler::DescriptorTypeNames.at(slot.type)));
        renderContext.renderer.bindTexture(*this, renderContext, texture, slot.setID, slot.bindingID, {}, aspect, viewType, arrayIndex, textureLayout);
    }
}

void Carrot::Pipeline::setSampler(const Carrot::Render::Context& renderContext, const std::string& slotName, const vk::Sampler& sampler) {
    auto iter = description.descriptorReflection.find(slotName);
    if (iter != description.descriptorReflection.end()) {
        const ShaderCompiler::BindingSlot& slot = iter->second;
        verify(slot.type == VK_DESCRIPTOR_TYPE_SAMPLER, Carrot::sprintf("Wrong function, expected VK_DESCRIPTOR_TYPE_SAMPLER, got %s", ShaderCompiler::DescriptorTypeNames.at(slot.type)));
        renderContext.renderer.bindSampler(*this, renderContext, sampler, slot.setID, slot.bindingID);
    }
}

void Carrot::Pipeline::setAccelerationStructure(const Carrot::Render::Context& renderContext, const std::string& slotName, const Carrot::AccelerationStructure& as) {
    auto iter = description.descriptorReflection.find(slotName);
    if (iter != description.descriptorReflection.end()) {
        const ShaderCompiler::BindingSlot& slot = iter->second;
        verify(slot.type == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, Carrot::sprintf("Wrong function, expected VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, got %s", ShaderCompiler::DescriptorTypeNames.at(slot.type)));
        renderContext.renderer.bindAccelerationStructure(*this, renderContext, as, slot.setID, slot.bindingID);
    }
}

std::span<const u8> Carrot::Pipeline::getRTShaderHandleBytes(const RenderingPipelineCreateInfo& createInfo, u32 groupIndex) const {
    const vk::PhysicalDeviceRayTracingPipelinePropertiesKHR& rtProps = driver.getPhysicalDeviceRTProperties();
    return std::span<const u8>(raytracingShaderGroupHandleBytes[createInfo]).subspan(groupIndex * rtProps.shaderGroupHandleSize, rtProps.shaderGroupHandleSize);
}

vk::Pipeline& Carrot::Pipeline::getOrCreatePipelineForRendering(const RenderingPipelineCreateInfo& createInfo) const {
    auto it = vkPipelines.find(createInfo);
    if(it == vkPipelines.end()) {
        if(description.type == PipelineType::Compute) {
            vk::ComputePipelineCreateInfo info = computePipelineTemplate.pipelineInfo;
            vkPipelines[createInfo] = std::move(driver.getLogicalDevice().createComputePipelineUnique(nullptr, info, nullptr).value);
        } else if (description.type == PipelineType::Raytracing) {
            vk::RayTracingPipelineCreateInfoKHR info = raytracingPipelineTemplate.pipelineInfo;
            vk::UniquePipeline& pipeline = vkPipelines[createInfo];
            Carrot::Vector<u8>& groupHandleBytes = raytracingShaderGroupHandleBytes[createInfo];
            pipeline = std::move(driver.getLogicalDevice().createRayTracingPipelineKHRUnique({}, {}, info).value);

            const vk::PhysicalDeviceRayTracingPipelinePropertiesKHR& rtProps = driver.getPhysicalDeviceRTProperties();
            const std::size_t handleSize = rtProps.shaderGroupHandleSize;
            groupHandleBytes.resize(raytracingPipelineTemplate.pipelineInfo.groupCount*handleSize);

            vk::Result r = driver.getLogicalDevice().getRayTracingShaderGroupHandlesKHR(*pipeline, 0, raytracingPipelineTemplate.pipelineInfo.groupCount, groupHandleBytes.bytes_size(), groupHandleBytes.data());
            verify(r == vk::Result::eSuccess, "Failed to init RT pipeline");
        } else {
            vk::GraphicsPipelineCreateInfo info = graphicsPipelineTemplate.pipelineInfo;

            vk::PipelineRenderingCreateInfo vkRenderingCreateInfo {
                .colorAttachmentCount = static_cast<u32>(createInfo.colorAttachments.size()),
                .pColorAttachmentFormats = createInfo.colorAttachments.data(),
                .depthAttachmentFormat = createInfo.depthFormat,
                .stencilAttachmentFormat = createInfo.stencilFormat,
            };
            info.pNext = &vkRenderingCreateInfo;
            vkPipelines[createInfo] = std::move(driver.getLogicalDevice().createGraphicsPipelineUnique(nullptr, info, nullptr).value);
        }

        if(!debugName.empty()) {
            DebugNameable::nameSingle(debugName, *vkPipelines[createInfo]);

            if (false && debugName.find("svgf") != std::string::npos) { // TODO: debug only
                std::optional<std::string> disassembly = driver.tryGetDisassembly(*vkPipelines[createInfo]);
                if (disassembly.has_value()) {
                    Carrot::IO::writeFile("/tmp/disasm.txt", disassembly->c_str(), disassembly->size());
                   // Carrot::Log::info("Disassembly is:\n%s", disassembly->c_str());
                }
            }
        }
    }
    return *vkPipelines[createInfo];
}

void Carrot::Pipeline::bind(const Render::CompiledPass& renderPass, const Carrot::Render::Context& renderContext, vk::CommandBuffer& commands, vk::PipelineBindPoint bindPoint, const std::vector<std::uint32_t>& dynamicOffsets) const {
    bind(renderPass.getPipelineCreateInfo(), renderContext, commands, bindPoint, dynamicOffsets);
}

void Carrot::Pipeline::bind(const RenderingPipelineCreateInfo& createInfo, const Carrot::Render::Context& renderContext, vk::CommandBuffer& commands, vk::PipelineBindPoint bindPoint, const std::vector<std::uint32_t>& dynamicOffsets) const {
    // TODO: find bindpoint automatically
    ZoneScopedN("Bind pipeline");
#ifdef TRACY_ENABLE
    std::string zoneText = Carrot::sprintf("Vertex = %s ; Fragment = %s ; Compute = %s", description.vertexShader.getName().c_str(), description.fragmentShader.getName().c_str(), description.computeShader.getName().c_str());
    ZoneText(zoneText.c_str(), zoneText.size());
#endif
    auto& pipeline = getOrCreatePipelineForRendering(createInfo);
    commands.bindPipeline(bindPoint, pipeline);

    bindOnlyDescriptorSets(renderContext, commands, bindPoint, dynamicOffsets);
}

void Carrot::Pipeline::bindOnlyDescriptorSets(const Carrot::Render::Context& renderContext, vk::CommandBuffer& commands, vk::PipelineBindPoint bindPoint, const std::vector<std::uint32_t>& dynamicOffsets) const {
    if (description.setCount == 0) {
        return;
    }
    std::vector<vk::DescriptorSet> setsToBind { description.setCount, VK_NULL_HANDLE };
    for(std::uint32_t i = 0; i < setsToBind.size(); i++) {
        setsToBind[i] = getDescriptorSets(renderContext, i)[renderContext.frameIndex];
    }

    commands.bindDescriptorSets(bindPoint, *layout, 0, setsToBind, dynamicOffsets);
}

const vk::PipelineLayout& Carrot::Pipeline::getPipelineLayout() const {
    return *layout;
}

const vk::DescriptorSetLayout& Carrot::Pipeline::getDescriptorSetLayout(std::uint32_t setID) const {
    const auto& set = description.descriptorSets.at(setID);
    switch(set.type) {
        case PipelineDescription::DescriptorSet::Type::Manual:
            return *descriptorSetLayouts[setID];

        case PipelineDescription::DescriptorSet::Type::Empty:
            return GetVulkanDriver().getEmptyDescriptorSetLayout();

        case PipelineDescription::DescriptorSet::Type::Materials:
            return GetRenderer().getMaterialSystem().getDescriptorSetLayout();

        case PipelineDescription::DescriptorSet::Type::Camera:
            return GetRenderer().getCameraDescriptorSetLayout();

        case PipelineDescription::DescriptorSet::Type::Lights:
            return GetRenderer().getLightingDescriptorSetLayout();

        case PipelineDescription::DescriptorSet::Type::Debug:
            return GetRenderer().getDebugDescriptorSetLayout();

        case PipelineDescription::DescriptorSet::Type::Viewport:
            return GetRenderer().getViewportDescriptorSetLayout();

        case PipelineDescription::DescriptorSet::Type::PerDraw:
            return GetRenderer().getPerDrawDescriptorSetLayout();

        default:
            std::terminate();
            return *((vk::DescriptorSetLayout*)nullptr);
    }
}

void Carrot::Pipeline::recreateDescriptorPool(uint32_t imageCount) {
    std::vector<vk::DescriptorPoolSize> sizes{};

    std::vector<NamedBinding> bindings{};
    std::uint32_t manualCount = 0;
    for(std::uint32_t setID = 0; setID < description.setCount; setID++) {
        if(description.descriptorSets[setID].type == PipelineDescription::DescriptorSet::Type::Manual) {
            manualCount++;
        }
        for(const auto& [stage, module] : stages->getModuleMap()) {
            module->addBindingsSet(stage, setID, bindings, description.constants);
        }
    }

    for(auto& binding : bindings) {
        presentBindings[binding.setID].emplace(binding.vkBinding.binding);
        if(binding.vkBinding.descriptorCount == 0) {
            Carrot::Log::warn("DescriptorCount is set to 0, replacing to 255 not to crash");
            binding.vkBinding.descriptorCount = 255;
        }
        sizes.emplace_back(vk::DescriptorPoolSize {
            .type = binding.vkBinding.descriptorType,
            .descriptorCount = imageCount*binding.vkBinding.descriptorCount,
        });
    }

    if(sizes.empty())
        return;

    vk::DescriptorPoolCreateInfo poolInfo{
            .flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
            .maxSets = imageCount * std::max(1u, manualCount),
            .poolSizeCount = static_cast<uint32_t>(sizes.size()),
            .pPoolSizes = sizes.data(),
    };

    descriptorPool = driver.getLogicalDevice().createDescriptorPoolUnique(poolInfo, driver.getAllocationCallbacks());

    allocateDescriptorSets();
}

void Carrot::Pipeline::allocateDescriptorSets() {
    generationNumber++;
    if(descriptorPool) {
        driver.getLogicalDevice().resetDescriptorPool(*descriptorPool);
    }
    descriptorSets.clear();
    descriptorSets.resize(description.setCount);
    for (std::uint32_t i = 0; i < description.setCount; ++i) {
        auto setIt = description.descriptorSets.find(i);
        if(setIt != description.descriptorSets.end()) { // not an empty set
            if(setIt->second.type == PipelineDescription::DescriptorSet::Type::Manual) {
                descriptorSets[i] = allocateManualDescriptorSets(i);
            }
        }
    }
}

std::vector<vk::DescriptorSet> Carrot::Pipeline::allocateManualDescriptorSets(std::uint32_t setID) {
    if(!descriptorPool) {
        return std::vector<vk::DescriptorSet>{MAX_FRAMES_IN_FLIGHT, vk::DescriptorSet{}};
    }
    std::vector<vk::DescriptorSetLayout> layouts{MAX_FRAMES_IN_FLIGHT, getDescriptorSetLayout(setID)};
    vk::DescriptorSetAllocateInfo allocateInfo {
        .descriptorPool = *descriptorPool,
        .descriptorSetCount = static_cast<uint32_t>(layouts.size()),
        .pSetLayouts = layouts.data(),
    };
    std::vector<vk::DescriptorSet> sets = driver.getLogicalDevice().allocateDescriptorSets(allocateInfo);

    for(std::size_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
        DebugNameable::nameSingle<vk::DescriptorSet>(Carrot::sprintf("Manual descriptor pipeline %s, set %d, frame %llu", description.originatingResource.getName().c_str(), setID, i), sets[i]);
    }

    std::vector<NamedBinding> bindings{};
    for(const auto& [stage, module] : stages->getModuleMap()) {
        module->addBindingsSet(stage, setID, bindings, description.constants);
    }

    // allocate default values
    std::vector<vk::WriteDescriptorSet> writes{bindings.size() * MAX_FRAMES_IN_FLIGHT};
    std::vector<vk::DescriptorBufferInfo> buffers{bindings.size() * MAX_FRAMES_IN_FLIGHT};
    std::vector<vk::DescriptorImageInfo> samplers{bindings.size() * MAX_FRAMES_IN_FLIGHT};
    std::vector<vk::DescriptorImageInfo> images{bindings.size() * MAX_FRAMES_IN_FLIGHT};

    std::uint32_t writeIndex = 0;
    for(const auto& binding : bindings) {
        for(std::size_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++) {
            auto& write = writes[writeIndex];
            bool wrote = false;

            switch (binding.vkBinding.descriptorType) {
                case vk::DescriptorType::eUniformBufferDynamic: {
                    auto& buffer = buffers[writeIndex];
                    if(binding.name == "Particles") {

                    } else {
                        TODO;
                    }
                    buffer.offset = 0;
                    write.pBufferInfo = buffers.data()+writeIndex;

                    writeIndex++;
                    wrote = true;
                }
                break;

                case vk::DescriptorType::eSampler: {
                    auto& sampler = samplers[writeIndex];
                    sampler.sampler = driver.getLinearSampler();
                    write.pImageInfo = samplers.data()+writeIndex;

                    writeIndex++;
                    wrote = true;
                }
                break;
            }

            if(wrote) {
                write.dstBinding = binding.vkBinding.binding;
                write.descriptorCount = binding.vkBinding.descriptorCount;
                write.descriptorType = binding.vkBinding.descriptorType;
                write.dstSet = sets[i];
            }
        }
    }

    driver.getLogicalDevice().updateDescriptorSets(writeIndex, writes.data(), 0, nullptr);
    return sets;
}

std::vector<vk::DescriptorSet> Carrot::Pipeline::getDescriptorSets(const Render::Context& renderContext, std::uint32_t setID) const {
    const auto& set = description.descriptorSets.at(setID);
    switch(set.type) {
        case PipelineDescription::DescriptorSet::Type::Manual:
            return descriptorSets[setID];

        case PipelineDescription::DescriptorSet::Type::Materials:
            return GetRenderer().getMaterialSystem().getDescriptorSets();

        case PipelineDescription::DescriptorSet::Type::Camera:
        {
            std::vector<vk::DescriptorSet> sets { MAX_FRAMES_IN_FLIGHT, renderContext.pViewport->getCameraDescriptorSet(renderContext) };
            return sets;
        }

        case PipelineDescription::DescriptorSet::Type::Lights:
        {
            Scene& currentRenderedScene = renderContext.pViewport->getScene().orElse(GetSceneManager().getMainScene());
            std::vector<vk::DescriptorSet> sets { MAX_FRAMES_IN_FLIGHT, currentRenderedScene.world.getLighting().getDescriptorSet(renderContext) };
            return sets;
        }

        case PipelineDescription::DescriptorSet::Type::Debug:
        {
            std::vector<vk::DescriptorSet> sets { MAX_FRAMES_IN_FLIGHT, GetRenderer().getDebugDescriptorSet(renderContext) };
            return sets;
        }

        case PipelineDescription::DescriptorSet::Type::Viewport:
        {
            std::vector<vk::DescriptorSet> sets { MAX_FRAMES_IN_FLIGHT, renderContext.pViewport->getViewportDescriptorSet(renderContext) };
            return sets;
        }

        case PipelineDescription::DescriptorSet::Type::PerDraw:
        {
            std::vector<vk::DescriptorSet> sets { MAX_FRAMES_IN_FLIGHT, renderContext.renderer.getPerDrawDescriptorSet(renderContext) };
            return sets;
        }

        case PipelineDescription::DescriptorSet::Type::Empty:
        default:
        {
            std::terminate(); // not allowed for this set type
            return *((std::vector<vk::DescriptorSet>*)nullptr);
        }
    }
}

Carrot::VertexFormat Carrot::Pipeline::getVertexFormat() const {
    return description.vertexFormat;
}

Carrot::PipelineType Carrot::Pipeline::getPipelineType(const std::string& name) {
    if(name == "lighting") {
        return PipelineType::Lighting;
    } else if(name == "gbuffer") {
        return PipelineType::GBuffer;
    } else if(name == "unlit-gbuffer") {
        return PipelineType::UnlitGBuffer;
    } else if(name == "blit") {
        return PipelineType::Blit;
    } else if(name == "skybox") {
        return PipelineType::Skybox;
    } else if(name == "particles") {
        return PipelineType::Particles;
    } else if(name == "denoising") {
        return PipelineType::Denoising;
    } else if(name == "compute") {
        return PipelineType::Compute;
    } else if(name == "raytracing") {
        return PipelineType::Raytracing;
    }
    return PipelineType::Unknown;
}

void Carrot::Pipeline::onSwapchainImageCountChange(std::size_t newCount) {
    allocateDescriptorSets();
}

void Carrot::Pipeline::onSwapchainSizeChange(Window& window, int newWidth, int newHeight) {

}

void Carrot::Pipeline::setDebugNames(const std::string& name) {
    debugName = name;
    for(auto& [_, pPipeline] : vkPipelines) {
        DebugNameable::nameSingle(name, *pPipeline);
    }
    for (u32 i = 0; i < descriptorSetLayouts.size(); i++) {
        vk::DescriptorSetLayout setLayout = *descriptorSetLayouts[i];
        if (setLayout) {
            nameSingle(Carrot::sprintf("%s (Descriptor set layout index %i)", this->debugName.c_str(), i), setLayout);
        }
    }
    DebugNameable::nameSingle(Carrot::sprintf("%s (Pipeline layout)", this->debugName.c_str()), *layout);
}

Carrot::PipelineDescription::PipelineDescription(const Carrot::IO::Resource jsonFile): originatingResource(jsonFile) {
    rapidjson::Document json;
    json.Parse(jsonFile.readText().c_str());

    if(json.HasMember("_import")) {
        Carrot::IO::Resource imported = jsonFile.relative(json["_import"].GetString());
        *this = PipelineDescription(imported);
        originatingResource = jsonFile; // otherwise the originatingResource would be considered to be the one we imported from.
    }

    if(json.HasMember("subpassIndex")) {
        subpassIndex = json["subpassIndex"].GetUint64();
    }
    if(json.HasMember("vertexShader")) {
        vertexShader = json["vertexShader"].GetString();
    }
    if(json.HasMember("fragmentShader")) {
        fragmentShader = json["fragmentShader"].GetString();
    }
    if(json.HasMember("computeShader")) {
        computeShader = json["computeShader"].GetString();
    }
    if(json.HasMember("taskShader")) {
        taskShader = json["taskShader"].GetString();
    }
    if(json.HasMember("meshShader")) {
        meshShader = json["meshShader"].GetString();
    }
    if(json.HasMember("raygenerationShader")) {
        raygenerationShader = json["raygenerationShader"].GetString();
    }
    if(json.HasMember("intersectionShader")) {
        intersectionShader = json["intersectionShader"].GetString();
    }
    if(json.HasMember("anyhitShader")) {
        anyHitShader = json["anyhitShader"].GetString();
    }
    if(json.HasMember("closestHitShader")) {
        closestHitShader = json["closestHitShader"].GetString();
    }
    if(json.HasMember("missShader")) {
        missShader = json["missShader"].GetString();
    }
    if(json.HasMember("vertexFormat")) {
        vertexFormat = Carrot::getVertexFormat(json["vertexFormat"].GetString());
    }
    if(json.HasMember("type")) {
        type = Pipeline::getPipelineType(json["type"].GetString());
    }

    if(json.HasMember("depthWrite")) {
        depthWrite = json["depthWrite"].GetBool();
    }
    if(json.HasMember("depthTest")) {
        depthTest = json["depthTest"].GetBool();
    }

    if(json.HasMember("constants")) {
        for(const auto& constant : json["constants"].GetObject()) {
            constants[std::string(constant.name.GetString())] = static_cast<std::uint32_t>(constant.value.GetUint64());
        }
    }

    if(json.HasMember("cull")) {
        cull = json["cull"].GetBool();
    }
    if(json.HasMember("alphaBlending")) {
        alphaBlending = json["alphaBlending"].GetBool();
    }

    if(json.HasMember("topology")) {
        std::string topologyStr = Carrot::toLowerCase(json["topology"].GetString());
        if(topologyStr == "triangles") {
            topology = vk::PrimitiveTopology::eTriangleList;
        } else if(topologyStr == "lines") {
            topology = vk::PrimitiveTopology::eLineList;
        } else {
            verify(false, "Unknown topology: " + topologyStr);
        }
    }

    if(json.HasMember("fillMode")) {
        polygonMode = PolygonModes[json["fillMode"].GetString()];
    }

    if(json.HasMember("descriptorSets")) {
        setCount = 0;
        auto sets = json["descriptorSets"].GetArray();
        for(const auto& setData : sets) {
            const auto set = setData.GetObject();
            const DescriptorSet::Type descriptorType = DescriptorSetType[set["type"].GetString()];
            const std::uint32_t setID = set["setID"].GetUint();
            descriptorSets[setID] = DescriptorSet {
                .type = descriptorType,
                .setID = setID,
            };

            setCount = std::max(setCount, setID+1);
        }
    }

    if (auto bindingIter = json.FindMember("bindings"); bindingIter != json.MemberEnd()) {
        auto asObj = bindingIter->value.GetObject();
        for (auto iter = asObj.MemberBegin(); iter != asObj.MemberEnd(); ++iter) {
            std::string_view bindingName { iter->name.GetString(), iter->name.GetStringLength() };
            auto asArray = iter->value.GetArray();
            const u32 setID = asArray[0].GetInt();
            const u32 bindingID = asArray[1].GetInt();
            const std::string_view typeName { asArray[2].GetString(), asArray[2].GetStringLength() };
            VkDescriptorType descriptorType = ShaderCompiler::DescriptorTypeNames[std::string(typeName)];
            descriptorReflection[std::string{bindingName}] = ShaderCompiler::BindingSlot { setID, bindingID, descriptorType };
        }
    }

    // TODO: coherency verifications

}

std::size_t std::hash<Carrot::RenderingPipelineCreateInfo>::operator()(const Carrot::RenderingPipelineCreateInfo& info) const noexcept {
    std::size_t h = 0;
    for (const vk::Format& colorFormat : info.colorAttachments) {
        Carrot::hash_combine(h, (std::size_t)colorFormat);
    }
    Carrot::hash_combine(h, (std::size_t)info.depthFormat);
    Carrot::hash_combine(h, (std::size_t)info.stencilFormat);
    return h;
}
