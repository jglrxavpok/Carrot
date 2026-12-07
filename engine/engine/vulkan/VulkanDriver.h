//
// Created by jglrxavpok on 11/03/2021.
//

#pragma once

#include <functional>
#include <optional>
#include <utility>
#include <vector>
#include <set>
#include <core/memory/NakedPtr.hpp>
#include <engine/render/resources/BufferAllocation.h>
#include <engine/utils/DeferredDestruction.h>
#include <GLFW/glfw3.h>
#include "engine/vulkan/SwapchainAware.h"
#include "engine/vulkan/SynchronizedQueue.h"
#include "core/memory/ThreadLocal.hpp"
#include "engine/Configuration.h"
#include "engine/Window.h"
#include "engine/render/resources/DeviceMemory.h"
#include "engine/render/TextureRepository.h"

namespace sol {
    class state;
}

namespace Carrot {
    namespace Render {
        class Texture;
        class ResourceRepository;
        struct Context;
        enum class Eye;
    };

    namespace VR {
        class Interface;
        class Session;
    }

    class Image;
    class Buffer;
    class Engine;
    class VulkanRenderer;
    class VulkanDriver;

    struct QueuePartition {
        std::optional<uint32_t> graphicsFamily;
        std::optional<uint32_t> presentFamily;
        std::optional<uint32_t> transferFamily;
        std::optional<uint32_t> computeFamily;

        // indices of the queues inside their respective family
        u32 graphicsQueueIndex = std::numeric_limits<u32>::max();
        u32 presentQueueIndex = std::numeric_limits<u32>::max();
        u32 transferQueueIndex = std::numeric_limits<u32>::max();
        u32 computeQueueIndex = std::numeric_limits<u32>::max();

        bool isComplete() const;

        // Fills 'output' with info required to create the queues used by this partition.
        // Priorities is also filled with the priority of each queue
        void toCreateInfo(Vector<vk::DeviceQueueCreateInfo>& output, Carrot::Vector<float>& priorities);
    };

    using DeferredImageDestruction = DeferredDestruction<vk::UniqueImage>;
    using DeferredImageViewDestruction = DeferredDestruction<vk::UniqueImageView>;
    using DeferredMemoryDestruction = DeferredDestruction<Carrot::DeviceMemory>;
    using DeferredBufferDestruction = DeferredDestruction<vk::UniqueBuffer>;
    using DeferredQueryPoolDestruction = DeferredDestruction<vk::UniqueQueryPool>;

    struct AccelerationStructureAndBackingMemory {
        vk::UniqueAccelerationStructureKHR as;
        Carrot::BufferAllocation backingMemory;
    };
    using DeferredAccelerationStructureDestruction = DeferredDestruction<AccelerationStructureAndBackingMemory>;

    /// Structure used to ensure code does not forget to free a command buffer
    struct CommandBufferToFree {
        vk::CommandPool originPool;
        vk::CommandBuffer buffer;
        bool freed = false;

        CommandBufferToFree(vk::CommandPool pool, vk::CommandBuffer buffer);
        ~CommandBufferToFree();
        CommandBufferToFree(const CommandBufferToFree& toCopy) = default;
        CommandBufferToFree& operator=(const CommandBufferToFree& toCopy) = default;

        void immediateFree(VulkanDriver& driver);
        void deferFree(VulkanDriver& driver);
    };

    class VulkanDriver: public SwapchainAware {
    public:
        VulkanDriver(Carrot::Window& window, Configuration config, Engine* engine, Carrot::VR::Interface* vrInterface);

        virtual ~VulkanDriver();

        /// Gets the queue indices of a given physical device
        QueuePartition findQueuePartition(const vk::PhysicalDevice& device);

        vk::Device& getLogicalDevice() { return *device; };

        vk::PhysicalDevice& getPhysicalDevice() { return physicalDevice; };

        vk::Instance& getInstance() { return *instance; };

        [[nodiscard]] const QueuePartition& getQueuePartitioning() const { return queuePartition; };

        const vk::AllocationCallbacks* getAllocationCallbacks() { return allocator; };

        Vulkan::SynchronizedQueue& getPresentQueue() { return *pPresentQueue; };
        Vulkan::SynchronizedQueue& getTransferQueue() { return *pTransferQueue; };
        Vulkan::SynchronizedQueue& getGraphicsQueue() { return *pGraphicsQueue; };
        std::uint32_t getGraphicsQueueIndex();
        Vulkan::SynchronizedQueue& getComputeQueue() { return *pComputeQueue; };

        /// Queries the format and present modes from a given physical device
        Carrot::SwapChainSupportDetails querySwapChainSupport(const vk::PhysicalDevice& device);

        /// Find the memory type compatible with the filter and the given properties
        uint32_t findMemoryType(uint32_t typeFilter, vk::MemoryPropertyFlags properties);

        vk::CommandPool& getThreadComputeCommandPool() { return *computeCommandPool.get(); };
        vk::CommandPool& getThreadGraphicsCommandPool() { return *graphicsCommandPool.get(); };
        vk::CommandPool& getThreadTransferCommandPool() { return *transferCommandPool.get(); };

        /// Performs a transfer operation on the transfer queue.
        /// \tparam CommandBufferConsumer function describing the operation. Takes a single vk::CommandBuffer& argument, and returns void.
        /// \param consumer function describing the operation
        template<typename CommandBufferConsumer>
        void performSingleTimeTransferCommands(CommandBufferConsumer consumer, bool waitFor = true, vk::Semaphore waitSemaphore = {}, vk::PipelineStageFlags2 waitDstFlags = static_cast<vk::PipelineStageFlagBits2>(0), vk::Semaphore signalSemaphore = {});

        /// Performs a graphics operation on the graphics queue.
        /// \tparam CommandBufferConsumer function describing the operation. Takes a single vk::CommandBuffer& argument, and returns void.
        /// \param consumer function describing the operation
        template<typename CommandBufferConsumer>
        void performSingleTimeGraphicsCommands(CommandBufferConsumer consumer, bool waitFor = true, vk::Semaphore waitSemaphore = {}, vk::PipelineStageFlags2 waitDstFlags = static_cast<vk::PipelineStageFlagBits2>(0), vk::Semaphore signalSemaphore = {});

        /// Performs a compute operation on the compute queue.
        /// \tparam CommandBufferConsumer function describing the operation. Takes a single vk::CommandBuffer& argument, and returns void.
        /// \param consumer function describing the operation
        template<typename CommandBufferConsumer>
        void performSingleTimeComputeCommands(CommandBufferConsumer consumer, bool waitFor = true, vk::Semaphore waitSemaphore = {}, vk::PipelineStageFlags2 waitDstFlags = static_cast<vk::PipelineStageFlagBits2>(0), vk::Semaphore signalSemaphore = {});

        template<typename CommandBufferConsumer>
        CommandBufferToFree recordStandaloneGraphicsBuffer(const CommandBufferConsumer& consumer);

        template<typename CommandBufferConsumer>
        CommandBufferToFree recordStandaloneTransferBuffer(const CommandBufferConsumer& consumer);

        template<typename CommandBufferConsumer>
        CommandBufferToFree recordStandaloneComputeBuffer(const CommandBufferConsumer& consumer);

        std::set<uint32_t> createGraphicsAndTransferFamiliesSet();

        Render::Texture& getDefaultTexture();

        const vk::Sampler& getLinearSampler() const;
        const vk::Sampler& getNearestSampler() const;

        /// Find the best available format for the depth texture
        vk::Format findDepthFormat();

        /// Find the best available format for the color textures
        vk::Format findHDRFormat();

        /// Find the best available format in the given candidates
        vk::Format findSupportedFormat(const std::vector<vk::Format>& candidates, vk::ImageTiling tiling,
                                       vk::FormatFeatureFlags features);

        const vk::Extent2D& getFinalRenderSize(Window& window) const;

        size_t getSwapchainImagesCount() const;

        vk::Format getSwapchainImageFormat() const;

        void createUniformBuffers();

        Window& getMainWindow();

        vk::Format getDepthFormat() { return depthFormat; };
        vk::Format getHDRFormat() { return hdrFormat; };

        const Configuration& getConfiguration() { return config; }

        bool hasDebugNames() const;

        vk::DescriptorSetLayout& getEmptyDescriptorSetLayout() { return *emptyDescriptorSetLayout; }

        Engine& getEngine();
        VulkanRenderer& getRenderer();

        void executeDeferredDestructionsNow();
        void newFrame(const Carrot::Render::Context& renderContext);

    public: // debug
        void breakOnNextVulkanError();

        //! Called when a device lost occurs, used to wait for Aftermath to complete its work
        void onDeviceLost();

        //! Adds a marker to the given command buffer, to help debugging if the GPU crashes
        void setMarker(vk::CommandBuffer& cmds, const std::string& markerData);

        template<typename... Args>
        void setFormattedMarker(vk::CommandBuffer& cmds, const char* format, Args&&... args) {
            setMarker(cmds, Carrot::sprintf(format, std::forward<Args>(args)...));
        }

        /// Writes current active gpu resources to "./gpu-resources.txt"
        void dumpActiveGPUResources();

        /**
         * Attempts to disassemble the input pipeline.
         * Disassembling the pipeline requires cooperation from the driver so it might not be available everywhere.
         * This has been tested with RADV
         *
         * @param pipeline pipeline to get disassembly of
         * @return the disassembled pipeline, or empty optional if it could not be disassembled
         */
        std::optional<std::string> tryGetDisassembly(const vk::Pipeline& pipeline);

    public:
        const vk::PhysicalDeviceFeatures& getPhysicalDeviceFeatures() const;
        const vk::PhysicalDeviceRayTracingPipelinePropertiesKHR& getPhysicalDeviceRTProperties() const;
        const vk::PhysicalDeviceLimits& getPhysicalDeviceLimits() const;

    public:
        void deferDestroy(const std::string& name, vk::UniqueImage&& image);
        void deferDestroy(const std::string& name, vk::UniqueImageView&& imageView);
        void deferDestroy(const std::string& name, Carrot::DeviceMemory&& memory);
        void deferDestroy(const std::string& name, vk::UniqueBuffer&& resource);
        void deferDestroy(const std::string& name, vk::UniqueQueryPool&& resource);
        void deferDestroy(const std::string& name, vk::UniqueAccelerationStructureKHR&& resource, Carrot::BufferAllocation&& backingMemory);

    public: // swapchain & viewport
        void updateViewportAndScissor(vk::CommandBuffer& commands, const vk::Extent2D& size);

        void onSwapchainImageCountChange(size_t newCount) override;

        void onSwapchainSizeChange(Window& window, int newWidth, int newHeight) override;

    public:
        void deferCommandBufferDestruction(vk::CommandPool commandPool, vk::CommandBuffer commandBuffer);

        /// Create a command pool for transfer operations
        vk::UniqueCommandPool createTransferCommandPool();

        /// Create a command pool for graphic operations
        vk::UniqueCommandPool createGraphicsCommandPool();

        /// Create a command pool for compute operations
        vk::UniqueCommandPool createComputeCommandPool();

    private:
        struct DeferredCommandBufferDestruction {
            vk::CommandPool pool;
            vk::CommandBuffer buffer;

            explicit DeferredCommandBufferDestruction(vk::CommandPool pool, vk::CommandBuffer buffer): pool(pool), buffer(buffer) {}
        };

        Window& mainWindow;
        Configuration config;

        std::mutex deviceMutex;
        std::mutex swapchainsMutex; // guards against multiple uses of swapchains at same time (for example acquire & present)

        const vk::AllocationCallbacks* allocator = nullptr;
        Engine* engine = nullptr;

        VR::Interface* vrInterface = nullptr;

        vk::UniqueInstance instance;
        vk::UniqueDebugUtilsMessengerEXT callback{};
        vk::PhysicalDevice physicalDevice{};
        vk::UniqueDevice device{};
        QueuePartition queuePartition{};

        // shared_ptr because two queues can be the same
        std::shared_ptr<Vulkan::SynchronizedQueue> pGraphicsQueue;
        std::shared_ptr<Vulkan::SynchronizedQueue> pPresentQueue;
        std::shared_ptr<Vulkan::SynchronizedQueue> pTransferQueue;
        std::shared_ptr<Vulkan::SynchronizedQueue> pComputeQueue;

        std::list<DeferredImageDestruction> deferredImageDestructions;
        std::list<DeferredImageViewDestruction> deferredImageViewDestructions;
        std::list<DeferredMemoryDestruction> deferredMemoryDestructions;
        std::list<DeferredBufferDestruction> deferredBufferDestructions;
        std::list<DeferredQueryPoolDestruction> deferredQueryPoolDestructions;
        std::list<DeferredAccelerationStructureDestruction> deferredAccelerationStructureDestructions;

        ThreadLocal<vk::UniqueCommandPool> graphicsCommandPool;
        ThreadLocal<vk::UniqueCommandPool> transferCommandPool;
        ThreadLocal<vk::UniqueCommandPool> computeCommandPool;

        std::shared_ptr<Render::Texture> defaultTexture = nullptr;

        vk::UniqueSampler linearRepeatSampler{};
        vk::UniqueSampler nearestRepeatSampler{};

        vk::PhysicalDeviceLimits physicalDeviceLimits{};
        vk::PhysicalDeviceFeatures physicalDeviceFeatures{};
        vk::PhysicalDeviceRayTracingPipelinePropertiesKHR rayTracingProperties{};
        vk::Format depthFormat = vk::Format::eUndefined;
        vk::Format hdrFormat = vk::Format::eUndefined;

        vk::UniqueDescriptorSetLayout emptyDescriptorSetLayout{};

        Async::SpinLock deferredDestroysLock;
        std::unordered_map<std::uint32_t, std::vector<DeferredCommandBufferDestruction>> deferredCommandBufferDestructions;

        /// Create Vulkan instance
        void createInstance();

        /// Check validation layers are supported (if NO_DEBUG disabled)
        bool checkValidationLayerSupport();

        /// Generate a vector with the required extensions for this application
        std::vector<const char *> getRequiredExtensions();

        /// Setups debug messages
        void setupDebugMessenger();

        /// Prepares a debug messenger
        void setupMessenger(vk::DebugUtilsMessengerCreateInfoEXT &ext);

        /// Select a GPU
        void pickPhysicalDevice();

        /// Rank physical device based on their capabilities
        int ratePhysicalDevice(const vk::PhysicalDevice& device);

        /// Fills the engine's capabilities based on the current graphics driver & hardware
        void fillRenderingCapabilities();

        /// Create the logical device to interface with Vulkan
        void createLogicalDevice();

        /// Check the given device supports the extensions inside VULKAN_DEVICE_EXTENSIONS (constants.h)
        bool checkDeviceExtensionSupport(const vk::PhysicalDevice& logicalDevice);

        void createDefaultTexture();

    public:
        void startFrame(const Render::Context& renderContext);

    public:
        void submitGraphics(const vk::SubmitInfo2& info, const vk::Fence& fence = {});
        void submitTransfer(const vk::SubmitInfo2& info, const vk::Fence& fence = {});
        void submitTransfer(const vk::SubmitInfo& info, const vk::Fence& fence = {});
        void submitCompute(const vk::SubmitInfo2& info, const vk::Fence& fence = {});

        std::mutex& getDeviceMutex();
        std::mutex& getSwapchainsMutex();

        /// Synchronized call to waitIdle of the logical device
        void waitDeviceIdle();

    private:
        template<typename CommandBufferConsumer>
        Carrot::CommandBufferToFree recordStandaloneBuffer(vk::CommandPool& commandPool, const CommandBufferConsumer& consumer);

        template<typename CommandBufferConsumer>
        void performSingleTimeCommands(vk::CommandPool& commandPool, const std::function<void(const vk::SubmitInfo2&, const vk::Fence&)>& submitAction, const std::function<void()>& waitAction, bool waitFor, vk::Semaphore waitSemaphore, vk::PipelineStageFlags2 waitDstFlags, vk::Semaphore signalSemaphore, CommandBufferConsumer consumer);

        // used by performSingleTimeCommands
        static void waitGraphics();
        static void waitTransfer();
        static void waitCompute();

    private: // memory inspection support
        vk::PhysicalDeviceMemoryProperties baseProperties{};

        vk::DeviceSize gpuHeapBudgets[VK_MAX_MEMORY_HEAPS] = {0};
        vk::DeviceSize gpuHeapUsages[VK_MAX_MEMORY_HEAPS] = {0};
    };
}

#include "VulkanDriver.ipp"