//
// Created by jglrxavpok on 10/03/2021.
//

#include "ResourceAllocator.h"
#include <engine/Engine.h>
#include <engine/console/RuntimeOption.hpp>
#include <vulkan/vk_enum_string_helper.h>

#include <vk_mem_alloc.h>

static vk::DeviceSize HeapSize = 1024 * 1024 * 1024; // 1GiB, no particular reason for this exact value
static Carrot::RuntimeOption ShowAllocatorDebug("Debug/Resource Allocator", false);
static Carrot::RuntimeOption ForceDedicatedBuffers("Debug/Force dedicated buffers", false); // TODO: push with false

namespace Carrot {
    ResourceAllocator::ResourceAllocator(VulkanDriver& device): device(device) {
        physicalLimits = device.getPhysicalDeviceLimits();
        accelerationStructureProperties = device.getPhysicalDevice().getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceAccelerationStructurePropertiesKHR>().get<vk::PhysicalDeviceAccelerationStructurePropertiesKHR>();

        stagingHeap = std::make_unique<Buffer>(device, HeapSize,
                                        vk::BufferUsageFlagBits::eTransferSrc
                                        | vk::BufferUsageFlagBits::eTransferDst
                                        | vk::BufferUsageFlagBits::eStorageBuffer
                                        | vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR
                                        | vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR,
                                        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
                                        std::set<uint32_t>{GetVulkanDriver().getQueuePartitioning().transferFamily.value()});
        stagingHeap->setDebugNames("ResourceAllocator heap for staging buffers");

        auto& driverQueueFamilies = GetVulkanDriver().getQueuePartitioning();
        deviceHeap = std::make_unique<Buffer>(device, HeapSize,
                                              vk::BufferUsageFlagBits::eStorageBuffer
                                              | vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR
                                              | vk::BufferUsageFlagBits::eUniformBuffer
                                              | vk::BufferUsageFlagBits::eVertexBuffer
                                              | vk::BufferUsageFlagBits::eIndexBuffer
                                              | vk::BufferUsageFlagBits::eTransferSrc
                                              | vk::BufferUsageFlagBits::eTransferDst
                                              | vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR
                                              | vk::BufferUsageFlagBits::eShaderBindingTableKHR
                                              ,
                                              vk::MemoryPropertyFlagBits::eDeviceLocal,
                                              std::set{driverQueueFamilies.graphicsFamily.value(), driverQueueFamilies.computeFamily.value(), driverQueueFamilies.transferFamily.value()});
        deviceHeap->setDebugNames("ResourceAllocator heap for device buffers");

        VmaVirtualBlock stagingBlock;
        VmaVirtualBlockCreateInfo blockInfo = {};
        blockInfo.size = HeapSize;
        VkResult r = vmaCreateVirtualBlock(&blockInfo, &stagingBlock);

        verify(r == VK_SUCCESS, Carrot::sprintf("Failed to create virtual block (%s)", string_VkResult(r)));
        verify(stagingBlock != nullptr, "Failed to create virtual block");
        stagingVirtualBlock = stagingBlock;

        VmaVirtualBlock deviceBlock;
        blockInfo = {};
        blockInfo.size = HeapSize;
        r = vmaCreateVirtualBlock(&blockInfo, &deviceBlock);

        verify(r == VK_SUCCESS, Carrot::sprintf("Failed to create virtual block (%s)", string_VkResult(r)));
        verify(deviceBlock != nullptr, "Failed to create virtual block");
        deviceVirtualBlock = deviceBlock;
    }

    ResourceAllocator::~ResourceAllocator() {
        // can hold references to staging buffers for copies
        deviceHeap = nullptr;
        stagingHeap = nullptr;
        cleanup(std::numeric_limits<u32>::max());
        vmaDestroyVirtualBlock((VmaVirtualBlock)stagingVirtualBlock);
        vmaDestroyVirtualBlock((VmaVirtualBlock)deviceVirtualBlock);
    }

    BufferAllocation ResourceAllocator::allocateStagingBuffer(vk::DeviceSize size, vk::DeviceSize alignment) {
        ZoneScoped;
        auto makeDedicated = [&](vk::DeviceSize dedicatedSize) {
            BufferAllocation result { this };
            dedicatedStagingBuffers.emplaceBack(allocateDedicatedBuffer(dedicatedSize, vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eStorageBuffer, vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent, std::set<uint32_t>{GetVulkanDriver().getQueuePartitioning().graphicsFamily.value(), GetVulkanDriver().getQueuePartitioning().computeFamily.value(), GetVulkanDriver().getQueuePartitioning().transferFamily.value()}));
            auto& pBuffer = dedicatedStagingBuffers.back();
            pBuffer->name("ResourceAllocator::allocateStagingBuffer");
            result.allocation = pBuffer.get();
            result.dedicated = true;
            result.view = pBuffer->getWholeView();
            return result;
        };
        VmaVirtualAllocationCreateInfo allocInfo = {0};
        allocInfo.size = size;
        allocInfo.alignment = std::lcm(alignment, physicalLimits.minStorageBufferOffsetAlignment);
        {
            Carrot::Async::LockGuard g{stagingAccess};
            BufferAllocation alloc = allocateInHeap(allocInfo, stagingVirtualBlock, *stagingHeap, makeDedicated);
            alloc.staging = true;
            return std::move(alloc);
        }
    }

    BufferAllocation ResourceAllocator::allocateDeviceBuffer(vk::DeviceSize size, vk::BufferUsageFlags usageFlags) {
        ZoneScoped;
        BufferAllocation result;
        multiAllocateDeviceBuffer({&result, 1}, { &size, 1 }, usageFlags);
        return result;
    }

    void ResourceAllocator::multiAllocateDeviceBuffer(std::size_t count, std::size_t stride, BufferAllocation* outputs, const vk::DeviceSize* sizes, vk::BufferUsageFlags usageFlags) {
        ZoneScoped;
        verify(stride != 0, "Stride must not be 0");
        auto makeDedicated = [&](vk::DeviceSize size) {
            BufferAllocation result { this };
            auto& driverQueueFamilies = GetVulkanDriver().getQueuePartitioning();
            dedicatedDeviceBuffers.emplaceBack(allocateDedicatedBuffer(size, usageFlags, vk::MemoryPropertyFlagBits::eDeviceLocal, std::set{driverQueueFamilies.graphicsFamily.value(), driverQueueFamilies.computeFamily.value(), driverQueueFamilies.transferFamily.value()}));
            auto& pBuffer = dedicatedDeviceBuffers.back();
            pBuffer->name("ResourceAllocator::allocateDeviceBuffer");
            result.allocation = pBuffer.get();
            result.dedicated = true;
            result.view = pBuffer->getWholeView();
            return result;
        };
        VmaVirtualAllocationCreateInfo allocInfo = {0};

        allocInfo.alignment = computeAlignment(usageFlags);

        {
            Carrot::Async::LockGuard g{deviceAccess};
            for(std::size_t i = 0; i < count; i++) {
                std::byte* outputPtr = reinterpret_cast<std::byte*>(outputs) + stride * i;
                const std::byte* sizePtr = reinterpret_cast<const std::byte*>(sizes) + stride * i;
                BufferAllocation* output = reinterpret_cast<BufferAllocation*>(outputPtr);
                const vk::DeviceSize size = *reinterpret_cast<const vk::DeviceSize*>(sizePtr);
                allocInfo.size = size;
                *output = allocateInHeap(allocInfo, deviceVirtualBlock, *deviceHeap, makeDedicated);
            }
        }
    }

    void ResourceAllocator::multiAllocateDeviceBuffer(std::span<BufferAllocation> output, std::span<const vk::DeviceSize> sizes, vk::BufferUsageFlags usageFlags) {
        ZoneScoped;
        verify(output.size() == sizes.size(), "Must be as many outputs as there are sizes");
        auto makeDedicated = [&](vk::DeviceSize size) {
            BufferAllocation result { this };
            auto& driverQueueFamilies = GetVulkanDriver().getQueuePartitioning();
            dedicatedDeviceBuffers.emplaceBack(allocateDedicatedBuffer(size, usageFlags, vk::MemoryPropertyFlagBits::eDeviceLocal, std::set{driverQueueFamilies.graphicsFamily.value(), driverQueueFamilies.computeFamily.value(), driverQueueFamilies.transferFamily.value()}));
            auto& pBuffer = dedicatedDeviceBuffers.back();
            pBuffer->name("ResourceAllocator::allocateDeviceBuffer");
            result.allocation = pBuffer.get();
            result.dedicated = true;
            result.view = pBuffer->getWholeView();
            return result;
        };
        VmaVirtualAllocationCreateInfo allocInfo = {0};

        allocInfo.alignment = computeAlignment(usageFlags);

        {
            Carrot::Async::LockGuard g{deviceAccess};
            for(std::size_t i = 0; i < output.size(); i++) {
                allocInfo.size = sizes[i];
                output[i] = allocateInHeap(allocInfo, deviceVirtualBlock, *deviceHeap, makeDedicated);
            }
        }
    }

    void ResourceAllocator::cleanup(u32 expirationFrame) {

        bool hasDeletedStuff = false;
        do {
            Carrot::Vector<UniquePtr<Buffer>> toDelete; // outside of lock so that calling Buffer destructor does not deadlock
            Carrot::Async::LockGuard g { graveyardAccess };
            if (!dedicatedBufferGraveyard.empty()) {
                for(std::int64_t index = dedicatedBufferGraveyard.size()-1; index >= 0; index--) {
                    auto& [frameIndex, pBuffer] = dedicatedBufferGraveyard[index];
                    if(frameIndex <= expirationFrame) {
                        toDelete.emplaceBack(std::move(pBuffer));
                        dedicatedBufferGraveyard.remove(index);
                    }
                }
            }
            if (!nonDedicatedBufferGraveyard.empty()) {
                for(std::int64_t index = nonDedicatedBufferGraveyard.size()-1; index >= 0; index--) {
                    auto& [frameIndex, block, isStaging] = nonDedicatedBufferGraveyard[index];
                    if(frameIndex <= expirationFrame) {
                        if(isStaging) {
                            Carrot::Async::LockGuard g { stagingAccess };
                            vmaVirtualFree((VmaVirtualBlock) stagingVirtualBlock, block);
                        } else {
                            Carrot::Async::LockGuard g { deviceAccess };
                            vmaVirtualFree((VmaVirtualBlock) deviceVirtualBlock, block);
                        }

                        nonDedicatedBufferGraveyard.remove(index);
                    }
                }
            }

            // TODO: request deletion from VulkanDriver?
            hasDeletedStuff = !toDelete.empty();
        } while (hasDeletedStuff);
    }

    void ResourceAllocator::beginFrame(const Render::Context& renderContext) {
        currentFrame = renderContext.frameNumber;

        // clear buffers that are no longer used
        cleanup(currentFrame);

        if(!ShowAllocatorDebug) {
            return;
        }
        if(ImGui::Begin("Resource Allocator")) {
            if(ImGui::CollapsingHeader("Staging buffers")) {
                if(ImGui::BeginChild("##staging buffers")) {

                }
                ImGui::EndChild();
            }

            if(ImGui::CollapsingHeader("Device buffers")) {
                if(ImGui::BeginChild("##device buffers", ImVec2(0,0), true)) {
                    VmaVirtualBlock block = reinterpret_cast<VmaVirtualBlock>(deviceVirtualBlock);
                    VmaStatistics stats;
                    vmaGetVirtualBlockStatistics(block, &stats);

                    ImGui::Text("Physical heap size: %llu bytes", HeapSize);
                    ImGui::Text("Virtual heap usage: %llu bytes", stats.allocationBytes);
                    ImGui::Text("Virtual allocation count: %u", stats.allocationCount);
                }
                ImGui::EndChild();
            }
        }
        ImGui::End();
    }

    BufferView ResourceAllocator::allocateBuffer(vk::DeviceSize size, vk::BufferUsageFlags usage,
                                                                 vk::MemoryPropertyFlags properties,
                                                                 const std::set<uint32_t>& families,
                                                                 std::source_location sourceLoc) {
        // TODO: proper allocation algorithm
        auto buffer = allocateDedicatedBuffer(size, usage, properties, families, sourceLoc);
        auto result = buffer->getWholeView();
        allocatedBuffers.emplaceBack(move(buffer));
        return result;
    }

    UniquePtr<Buffer> ResourceAllocator::allocateDedicatedBuffer(vk::DeviceSize size, vk::BufferUsageFlags usage,
                                                                          vk::MemoryPropertyFlags properties,
                                                                          const std::set<uint32_t>& families,
                                                                          std::source_location sourceLoc) {
        auto pBuffer = makeUnique<Buffer>(Allocator::getDefault(), device, size, usage, properties, families);
        pBuffer->name(Carrot::sprintf("ResourceAllocator::allocateDedicatedBuffer %s:%d", sourceLoc.file_name(), sourceLoc.line()));
        return pBuffer;
    }

    void ResourceAllocator::freeBufferView(BufferView& view) {
        // TODO: proper allocation algorithm
        allocatedBuffers.removeIf([&](const auto& p) { return p->getVulkanBuffer() == view.getBuffer().getVulkanBuffer(); });
    }

    vk::DeviceSize ResourceAllocator::computeAlignment(vk::BufferUsageFlags usageFlags) const {
        vk::DeviceSize alignment = 1;
        if(usageFlags & vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR) {
            alignment = std::max(alignment, static_cast<vk::DeviceSize>(accelerationStructureProperties.minAccelerationStructureScratchOffsetAlignment));
        }
        if(usageFlags & vk::BufferUsageFlagBits::eUniformBuffer) {
            alignment = std::max(alignment, static_cast<vk::DeviceSize>(physicalLimits.minUniformBufferOffsetAlignment));
        }
        if(usageFlags & (vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eStorageBuffer)) {
            alignment = std::max(alignment, static_cast<vk::DeviceSize>(physicalLimits.minStorageBufferOffsetAlignment));
        }
        if(usageFlags & (vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR)) {
            // TODO: which value is valid?
            alignment = std::max(alignment, static_cast<vk::DeviceSize>(std::max(static_cast<vk::DeviceSize>(16), physicalLimits.minStorageBufferOffsetAlignment)));
        }
        if(usageFlags & (vk::BufferUsageFlagBits::eShaderBindingTableKHR)) {
            alignment = std::max(alignment, static_cast<vk::DeviceSize>(GetVulkanDriver().getPhysicalDeviceRTProperties().shaderGroupBaseAlignment));
        }
        return alignment;
    }

    void ResourceAllocator::freeStagingBuffer(BufferAllocation* buffer) {
        Carrot::Async::LockGuard g { graveyardAccess };
        if(buffer->dedicated) {
            // it is possible that the buffer is deleted from the "tick"/"logic" part of the engine, but the renderer still uses it
            //  so don't delete the buffer immediately
            auto moveToGraveyard = [&](Vector<UniquePtr<Buffer>>& buffers) {
                for(std::int64_t index = 0; index < buffers.size();) {
                    auto& pBuffer = buffers[index];
                    if(pBuffer.get() == (Carrot::Buffer*)buffer->allocation) {
                        dedicatedBufferGraveyard.emplaceBack(Pair{ currentFrame+MAX_FRAMES_IN_FLIGHT, std::move(pBuffer) });
                        buffers.remove(index);
                    } else {
                        index++;
                    }
                }
            };
            if(buffer->staging) {
                Carrot::Async::LockGuard g { stagingAccess };
                moveToGraveyard(dedicatedStagingBuffers);
            } else {
                Carrot::Async::LockGuard g { deviceAccess };
                moveToGraveyard(dedicatedDeviceBuffers);
            }
        } else {
            nonDedicatedBufferGraveyard.emplaceBack(Triplet{ currentFrame + MAX_FRAMES_IN_FLIGHT, static_cast<VmaVirtualAllocation>(buffer->allocation), buffer->staging});
        }
    }

    BufferAllocation ResourceAllocator::allocateInHeap(const VmaVirtualAllocationCreateInfo& allocInfo,
                                                       void* virtualBlock,
                                                       Carrot::Buffer& heapStorage,
                                                       std::function<BufferAllocation(vk::DeviceSize)> makeDedicated) {
        if(allocInfo.size > HeapSize || ForceDedicatedBuffers) {
            // TODO: support for multiple heaps?
            return makeDedicated(allocInfo.size);
        }

        VmaVirtualAllocationCreateInfo copy = allocInfo;
        copy.pUserData = (void*)(u64)GetRenderer().getFrameCount();
        VmaVirtualBlock block = reinterpret_cast<VmaVirtualBlock>(virtualBlock);
        VmaVirtualAllocation alloc;
        VkDeviceSize offset;
        VkResult result = vmaVirtualAllocate(block, &copy, &alloc, &offset);
        if(result == VK_SUCCESS) {
            BufferAllocation resultBuffer {this };
            resultBuffer.allocation = alloc;
            resultBuffer.dedicated = false;
            resultBuffer.view = heapStorage.getWholeView().subView(offset, copy.size);
           // resultBuffer.name("Unnamed suballoc");
            return resultBuffer;
        } else {
            // if we reach here, no block has space available, create a dedicated buffer
            return makeDedicated(copy.size);
        }
    }
}