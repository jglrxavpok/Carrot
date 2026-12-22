//
// Created by jglrxavpok on 05/11/2021.
//

#include "Lights.h"

#include <utility>
#include <engine/math/Transform.h>
#include <engine/vulkan/VulkanDefines.h>

#include "engine/Engine.h"
#include "engine/render/resources/ResourceAllocator.h"
#include "engine/utils/Macros.h"
#include "engine/console/RuntimeOption.hpp"
#include "core/math/BasicFunctions.h"

static Carrot::RuntimeOption DebugFogConfig("Engine/Fog config", false);

namespace Carrot::Render {
    static const std::uint32_t BindingCount = 5;

    GPULight::GPULight() {
        point.position = glm::vec3{0};
        point.constantAttenuation = 1.0f;
        point.linearAttenuation = 0.09f;
        point.quadraticAttenuation = 0.032f;
    }

    Lighting::Lighting(): lightSpatialPartition(GetRenderer(), 1) {
        reallocateLightBuffers(DefaultLightBufferSize);
        reallocateEmissiveBuffers();
        std::array<vk::DescriptorPoolSize, BindingCount> poolSizes = {
                vk::DescriptorPoolSize {
                        .type = vk::DescriptorType::eStorageBuffer,
                        .descriptorCount = MAX_FRAMES_IN_FLIGHT,
                },
                vk::DescriptorPoolSize {
                        .type = vk::DescriptorType::eStorageBuffer,
                        .descriptorCount = MAX_FRAMES_IN_FLIGHT,
                },
                vk::DescriptorPoolSize {
                        .type = vk::DescriptorType::eStorageBuffer,
                        .descriptorCount = MAX_FRAMES_IN_FLIGHT,
                },
                vk::DescriptorPoolSize {
                        .type = vk::DescriptorType::eStorageBuffer,
                        .descriptorCount = MAX_FRAMES_IN_FLIGHT,
                },
                vk::DescriptorPoolSize {
                        .type = vk::DescriptorType::eStorageBuffer,
                        .descriptorCount = MAX_FRAMES_IN_FLIGHT,
                },
        };
        descriptorSetPool = GetVulkanDevice().createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo {
                .flags = vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind | vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
                .maxSets = MAX_FRAMES_IN_FLIGHT,
                .poolSizeCount = static_cast<std::uint32_t>(poolSizes.size()),
                .pPoolSizes = poolSizes.data(),
        });

        aabbPrimitive = lightSpatialPartition.addPrimitiveBottomLevel(Math::AABB{glm::vec3(-1), glm::vec3(+1)});
        reallocateDescriptorSets();
    }

    LightHandle Lighting::create() {
        auto ptr = lightHandles.emplace();
        if(lightHandles.getMaxIndex() >= lightBufferSize) {
            reallocateLightBuffers(Carrot::Math::nextPowerOf2(lightHandles.getMaxIndex()+1));
        }

        //ptr->partitionElement = lightSpatialPartition.addInstance(aabbPrimitive);
        //ptr->partitionElement->customIndex = ptr->getHandle().getIndex();
        return ptr;
    }

    EmissiveMeshHandle Lighting::createEmissiveMeshHandle() {
        auto ptr = emissiveMeshes.emplace();
        Async::LockGuard g { emissiveMeshesAccess };
        if (emissiveMeshes.getMaxIndex() >= emissiveMeshesBuffer.view.getSize() / sizeof(GPUEmissiveMesh)) {
            requestReallocateEmissiveBuffers = true;
        }

        ptr->partitionElement = lightSpatialPartition.addInstance(aabbPrimitive);
        ptr->partitionElement->customIndex = 0x8000'0000 | ptr->getHandle().getIndex();
        return ptr;
    }

    GPULight& Lighting::getLightGPUData(const LightHandle& handle) {
        Data* data = reinterpret_cast<Data*>(dataBytes.data());
        auto* lightPtr = data->lights;
        return lightPtr[handle.getIndex()];
    }

    void Lighting::reallocateLightBuffers(std::uint32_t lightCount) {
        lightBufferSize = std::max(lightCount, DefaultLightBufferSize);
        lightBuffer = GetResourceAllocator().allocateDedicatedBuffer(
                sizeof(Data) + lightBufferSize * sizeof(GPULight),
                vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
                vk::MemoryPropertyFlagBits::eDeviceLocal
        );
        dataBytes.resize(lightBuffer->getSize());

        activeLightsBuffer = GetResourceAllocator().allocateDedicatedBuffer(
                sizeof(Data) + lightBufferSize * sizeof(std::uint32_t),
                vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
                vk::MemoryPropertyFlagBits::eDeviceLocal
        );
        activeLightsDataBytes.resize(activeLightsBuffer->getSize());

        descriptorNeedsUpdate = std::vector<bool>(descriptorSets.size(), true);
    }

    void Lighting::reallocateEmissiveBuffers() {
        const u32 emissiveMeshCount = emissiveMeshes.getMaxIndex()+1;
        emissiveMeshesBuffer = GetResourceAllocator().allocateDeviceBuffer(sizeof(GPUEmissiveMesh) * emissiveMeshCount,
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst);
        activeEmissiveMeshesBuffer = GetResourceAllocator().allocateDeviceBuffer(sizeof(u32) * emissiveMeshCount,
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst);
        activeEmissiveMeshesCountBuffer = GetResourceAllocator().allocateDeviceBuffer(sizeof(u32) * 1,
            vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst);
        emissiveMeshesBytes.resize(emissiveMeshCount);
        activeEmissiveMeshes.resize(emissiveMeshCount);

        descriptorNeedsUpdate = std::vector<bool>(descriptorSets.size(), true);
    }

    void Lighting::bind(const Context& renderContext, vk::CommandBuffer& cmds, std::uint32_t index, vk::PipelineLayout pipelineLayout, vk::PipelineBindPoint bindPoint) {
        cmds.bindDescriptorSets(bindPoint, pipelineLayout, index, {descriptorSets[renderContext.frameIndex]}, {});
    }

    const Carrot::AccelerationStructure& Lighting::getLightPartitioning(const Render::Context& context) const {
        return *lightSpatialPartition.getTopLevelAS(context);
    }

    const Carrot::RaytracingScene& Lighting::getLightPartitioningRTScene() const {
        return lightSpatialPartition;
    }

    bool Lighting::hasLightPartitioning(const Render::Context& context) const {
        return lightSpatialPartition.getTopLevelAS(context) != nullptr;
    }

    void Lighting::drawDebug() {
        if(DebugFogConfig) {
            bool open = true;
            if(ImGui::Begin("Fog config", &open)) {
                ImGui::DragFloat("Distance", &fogDistance);
                ImGui::DragFloat("Depth", &fogDepth);
                float color[3] = { fogColor.x, fogColor.y, fogColor.z };
                if(ImGui::DragFloat3("Color", color)) {
                    fogColor = { color[0], color[1], color[2] };
                }
            }
            ImGui::End();

            if(!open) {
                DebugFogConfig.setValue(false);
            }
        }
    }

    void Lighting::writeToGPU(const LightHandle& handle, const Carrot::Render::Context& renderContext) {
        if (!handle) return;
        getLightGPUData(handle) = static_cast<GPULight&>(*handle);
    }

    void Lighting::onFrame(const Context& renderContext) {
        lightHandles.cleanup();
        Data* data = reinterpret_cast<Data*>(dataBytes.data());
        ActiveLightsData* activeLightsData = reinterpret_cast<ActiveLightsData*>(activeLightsDataBytes.data());
        data->lightCount = lightBufferSize;
        data->ambient = ambientColor;
        data->fogColor = fogColor;
        data->fogDepth = fogDepth;
        data->fogDistance = fogDistance;

        std::uint32_t activeCount = 0;
        lightHandles.iterate([&](Light& light) {
            const bool isLightEnabled = (light.flags & LightFlags::Enabled) != LightFlags::None;
            //light.partitionElement->enabled = isLightEnabled;
            if(isLightEnabled) {
                activeLightsData->indices[activeCount] = light.getHandle().getIndex();
                activeCount++;

                if (false) { // TODO
                    Math::Transform transform;
                    switch (light.type) {
                        case LightType::Directional:
                            transform.scale = glm::vec3(1'00'000); // I hope 1000km is enough for everyone
                            break;

                        case LightType::Spot: // TODO: spots could be more constrained
                            transform.position = light.point.position;
                            transform.scale = glm::vec3(1'000); // I hope 1km is enough for everyone
                            break;

                        case LightType::Point: {
                            transform.position = light.point.position;

                            // find distance for which the light intensity is < 0.01
                            const float a = light.point.quadraticAttenuation;
                            const float b = light.point.linearAttenuation;
                            const float c = light.point.constantAttenuation - light.intensity / 0.01f;
                            const float determinant = b * b - 4 * a * c;
                            const float root1 = (-b - sqrt(determinant)) / (2*a);
                            const float root2 = (-b + sqrt(determinant)) / (2*a);
                            float maxDist = 0.0f;
                            if (root1 > 0) {
                                if (root2 > 0) {
                                    maxDist = std::min(root1, root2);
                                } else {
                                    maxDist = root1;
                                }
                            } else {
                                maxDist = root2;
                            }

                            transform.scale = glm::vec3(maxDist);
                        }
                        break;
                    }
                    light.partitionElement->transform = transform.toTransformMatrix();
                }
            }
        });

        activeLightsData->count = activeCount;

        lightBuffer->getWholeView().uploadForFrame(dataBytes.data(), dataBytes.bytes_size());
        activeLightsBuffer->getWholeView().uploadForFrame(activeLightsDataBytes.data(), activeLightsDataBytes.bytes_size());

        {
            emissiveMeshes.cleanup();
            Async::LockGuard g {emissiveMeshesAccess};
            if (requestReallocateEmissiveBuffers) {
                reallocateEmissiveBuffers();
                requestReallocateEmissiveBuffers = false;
            }
            activeEmissiveMeshesCount = 0;
            emissiveMeshes.iterate([&](EmissiveMesh& mesh) {
                const u32 index = mesh.getHandle().getIndex();
                emissiveMeshesBytes[index] = static_cast<GPUEmissiveMesh&>(mesh);

                mesh.partitionElement->enabled = mesh.active;

                if (mesh.active) {
                    activeEmissiveMeshes[activeEmissiveMeshesCount] = index;
                    activeEmissiveMeshesCount++;

                    {
                        Math::Transform transform;
                        transform.fromMatrix(mesh.transform);

                        Math::Sphere s = mesh.objectSpaceBoundingSphere;
                        s.transform(mesh.transform);
                        s.radius += 20.0f;

                        transform.scale = glm::vec3(s.radius);
                        transform.position = s.center;
                        transform.rotation = glm::identity<glm::quat>();
                        mesh.partitionElement->transform = transform.toTransformMatrix();
                        mesh.partitionElement->flags &= ~vk::GeometryInstanceFlagBitsKHR::eForceOpaque; // need any hit shaders

                        // debug only
                        if (false)
                        {
                            renderContext.renderer.renderWireframeSphere(renderContext, mesh.partitionElement->transform, 1.0f, glm::vec4(0,1,0,1));
                        }
                    }
                }
            });
        }

        emissiveMeshesBuffer.view.uploadForFrame(emissiveMeshesBytes.data(), emissiveMeshesBytes.bytes_size());
        activeEmissiveMeshesBuffer.view.uploadForFrame(activeEmissiveMeshes.data(), activeEmissiveMeshes.bytes_size());

        activeEmissiveMeshesCountBuffer.view.uploadForFrame(&activeEmissiveMeshesCount, sizeof(u32));

        if(descriptorNeedsUpdate[renderContext.frameIndex]) {
            auto& set = descriptorSets[renderContext.frameIndex];
            auto lightBufferInfo = lightBuffer->getWholeView().asBufferInfo();
            auto activeLightsInfo = activeLightsBuffer->getWholeView().asBufferInfo();
            auto emissiveMeshesBufferInfo = emissiveMeshesBuffer.view.asBufferInfo();
            auto activeEmissiveMeshesBufferInfo = activeEmissiveMeshesBuffer.view.asBufferInfo();
            auto activeEmissiveMeshesCountBufferInfo = activeEmissiveMeshesCountBuffer.view.asBufferInfo();
            std::array<vk::WriteDescriptorSet, BindingCount> writes = {
                    // Lights buffer
                    vk::WriteDescriptorSet {
                            .dstSet = set,
                            .dstBinding = 0,
                            .descriptorCount = 1,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &lightBufferInfo,
                    },

                    // Active lights buffer
                    vk::WriteDescriptorSet {
                            .dstSet = set,
                            .dstBinding = 1,
                            .descriptorCount = 1,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &activeLightsInfo,
                    },
                    // Emissive meshes buffer
                    vk::WriteDescriptorSet {
                            .dstSet = set,
                            .dstBinding = 2,
                            .descriptorCount = 1,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &emissiveMeshesBufferInfo,
                    },
                    // Active emissive meshes buffer
                    vk::WriteDescriptorSet {
                            .dstSet = set,
                            .dstBinding = 3,
                            .descriptorCount = 1,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &activeEmissiveMeshesBufferInfo,
                    },
                    // Active emissive meshes count buffer
                    vk::WriteDescriptorSet {
                            .dstSet = set,
                            .dstBinding = 4,
                            .descriptorCount = 1,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &activeEmissiveMeshesCountBufferInfo,
                    },
            };

            GetVulkanDevice().updateDescriptorSets(writes, {});
            descriptorNeedsUpdate[renderContext.frameIndex] = false;
        }

        lightSpatialPartition.onFrame(renderContext);
    }

    void Lighting::reallocateDescriptorSets() {
        std::vector<vk::DescriptorSetLayout> layouts{MAX_FRAMES_IN_FLIGHT, GetRenderer().getLightingDescriptorSetLayout()};
        descriptorSets = GetVulkanDevice().allocateDescriptorSets(vk::DescriptorSetAllocateInfo {
                .descriptorPool = *descriptorSetPool,
                .descriptorSetCount = MAX_FRAMES_IN_FLIGHT,
                .pSetLayouts = layouts.data(),
        });

        for(auto& set : descriptorSets) {
            DebugNameable::nameSingle("lights", set);
        }
        descriptorNeedsUpdate = std::vector<bool>(descriptorSets.size(), true);
    }

    void Lighting::onSwapchainImageCountChange(size_t newCount) {
        reallocateDescriptorSets();
    }

    void Lighting::onSwapchainSizeChange(Carrot::Window& window, int newWidth, int newHeight) {
        // no-op
    }

    LightType Light::fromString(std::string_view str) {
        if(stricmp(str.data(), "point") == 0) {
            return LightType::Point;
        }
        if(stricmp(str.data(), "directional") == 0) {
            return LightType::Directional;
        }
        if(stricmp(str.data(), "spot") == 0) {
            return LightType::Spot;
        }
        verify(false, "Unknown light type!");
    }

    const char* Light::nameOf(const LightType& type) {
        switch(type) {
            case LightType::Point:
                return "Point";

            case LightType::Directional:
                return "Directional";

            case LightType::Spot:
                return "Spot";
        }
        verify(false, "Unknown light type!");
    }

    vk::UniqueDescriptorSetLayout Lighting::makeDescriptorSetLayout() {
        vk::ShaderStageFlags stageFlags = Carrot::AllVkStages;
        std::array<vk::DescriptorSetLayoutBinding, BindingCount> bindings = {
            // Light Buffer
            vk::DescriptorSetLayoutBinding {
                .binding = 0,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .descriptorCount = 1,
                .stageFlags = stageFlags
        },

        // Active Lights Buffer
        vk::DescriptorSetLayoutBinding {
            .binding = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = stageFlags
            },

        // Emissive meshes
        vk::DescriptorSetLayoutBinding {
            .binding = 2,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = stageFlags
            },
        // Active Emissive meshes
        vk::DescriptorSetLayoutBinding {
            .binding = 3,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = stageFlags
            },
        // Active Emissive meshes count
        vk::DescriptorSetLayoutBinding {
            .binding = 4,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = stageFlags
            },
        };
        return GetVulkanDevice().createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo {
                .bindingCount = static_cast<std::uint32_t>(bindings.size()),
                .pBindings = bindings.data(),
        });
    }

}
