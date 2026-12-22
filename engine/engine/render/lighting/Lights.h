//
// Created by jglrxavpok on 06/03/2021.
//

#pragma once
#include <core/UniquePtr.hpp>
#include <core/containers/HandleStorage.hpp>
#include <engine/render/raytracing/RaytracingScene.h>
#include <engine/render/resources/BufferAllocation.h>

#include "core/utils/WeakPool.hpp"
#include "engine/render/RenderContext.h"
#include <glm/glm.hpp>

namespace Carrot::Render {
    using bool32 = uint32_t;
    class Lighting;

    enum class LightType: std::uint8_t {
        Point,
        Directional,
        Spot,
    };

    enum class LightFlags : std::uint8_t {
        None = 0,
        Enabled = 1 << 0,
    };

    struct GPULight {
        glm::vec3 color{1.0f};
        LightFlags flags = LightFlags::None;

        LightType type = LightType::Point;
        float intensity = 1.0f;

        union {
            struct {
                glm::vec3 position;
                float constantAttenuation;
                float linearAttenuation;
                float quadraticAttenuation;
            } point;

            struct {
                glm::vec3 position;
                glm::vec3 direction;
                float cutoffCosAngle;
                float outerCutoffCosAngle;
            } spot;

            struct {
                glm::vec3 direction;
            } directional;
        };

        GPULight();
    };

    struct GPUEmissiveMesh {
        vk::DeviceAddress vertices;
        vk::DeviceAddress indices;
        u32 triangleCount = 0;
        glm::mat4 transform{1.0f};
        u32 materialIndex = 0;
        Math::Sphere objectSpaceBoundingSphere;
    };

    struct EmissiveMesh: public GPUEmissiveMesh, public HandleBased<EmissiveMesh> {
        bool active = false;

        std::shared_ptr<InstanceHandle> partitionElement;
    };

    struct Light: public GPULight, public HandleBased<Light> {
        static LightType fromString(std::string_view str);
        static const char* nameOf(const LightType& type);

        std::shared_ptr<InstanceHandle> partitionElement;
    };

    static Render::LightFlags operator&(Render::LightFlags lhs, Render::LightFlags rhs) {
        using IntType = std::underlying_type_t<LightFlags>;
        return static_cast<Render::LightFlags>(static_cast<IntType>(lhs) & static_cast<IntType>(rhs));
    }

    class Lighting;

    using LightHandle = Handle<Light>;
    using EmissiveMeshHandle = Handle<EmissiveMesh>;

    class Lighting: public SwapchainAware {
    public:
        explicit Lighting();

    public:
        glm::vec3& getAmbientLight() { return ambientColor; }
        const glm::vec3& getAmbientLight() const { return ambientColor; }

        LightHandle create();

        EmissiveMeshHandle createEmissiveMeshHandle();

    public:
        void bind(const Context& renderContext, vk::CommandBuffer& cmds, std::uint32_t index, vk::PipelineLayout pipelineLayout, vk::PipelineBindPoint bindPoint = vk::PipelineBindPoint::eGraphics);
        void onFrame(const Carrot::Render::Context& renderContext);
        void drawDebug();

        void writeToGPU(const LightHandle& handle, const Carrot::Render::Context& renderContext);

    public:
        static vk::UniqueDescriptorSetLayout makeDescriptorSetLayout();
        vk::DescriptorSet getDescriptorSet(const Render::Context& context) { return descriptorSets[context.frameIndex]; }

        const Carrot::AccelerationStructure& getLightPartitioning(const Render::Context& context) const;
        const Carrot::RaytracingScene& getLightPartitioningRTScene() const; // TODO: probably should not expose this?
        bool hasLightPartitioning(const Render::Context& context) const;

    public:
        void onSwapchainImageCountChange(size_t newCount) override;
        void onSwapchainSizeChange(Window& window, int newWidth, int newHeight) override;

    private:
        /// Reference to data on GPU
        GPULight& getLightGPUData(const LightHandle& handle);

        void reallocateLightBuffers(std::uint32_t lightCount);
        void reallocateEmissiveBuffers();
        void reallocateDescriptorSets();

    private:
        vk::UniqueDescriptorPool descriptorSetPool{};
        std::vector<vk::DescriptorSet> descriptorSets;
        std::vector<bool> descriptorNeedsUpdate;

    private:
        constexpr static std::uint32_t DefaultLightBufferSize = 16;

        HandleStorage<Light> lightHandles;
        HandleStorage<EmissiveMesh> emissiveMeshes;
        glm::vec3 ambientColor {1.0f};

        struct Data {
            glm::vec3 ambient {1.0f};
            std::uint32_t lightCount;

            // Color of fog
            glm::vec3 fogColor { 0.0 };
            float fogDistance = std::numeric_limits<float>::infinity();

            // Distance over which fog fades out
            float fogDepth = 1.0f;

            GPULight lights[];
        };

        struct ActiveLightsData {
            std::uint32_t count = 0;

            std::uint32_t indices[];
        };

        Carrot::Vector<u8> dataBytes;
        Carrot::Vector<u8> activeLightsDataBytes;
        std::size_t lightBufferSize = 0; // in number of lights
        UniquePtr<Carrot::Buffer> lightBuffer = nullptr;
        UniquePtr<Carrot::Buffer> activeLightsBuffer = nullptr;

        Carrot::BufferAllocation emissiveMeshesBuffer;
        Carrot::Vector<GPUEmissiveMesh> emissiveMeshesBytes;
        Carrot::Vector<u32> activeEmissiveMeshes;

        Carrot::BufferAllocation activeEmissiveMeshesBuffer;

        u32 activeEmissiveMeshesCount = 0;
        Carrot::BufferAllocation activeEmissiveMeshesCountBuffer;

        bool requestReallocateEmissiveBuffers = false;
        Carrot::Async::SpinLock emissiveMeshesAccess;

        // Distance at which fog starts
        float fogDistance = std::numeric_limits<float>::infinity();

        // Distance over which fog fades out
        float fogDepth = 1.0f;

        // Color of fog
        glm::vec3 fogColor { 0.0 };

        // Inspired from https://horizon-lab.org/pubs/ppopp22.pdf "RTNN: Accelerating Neighbor Search Using Hardware Ray Tracing": use HWRT to quickly find lights close to a given position
        RaytracingScene lightSpatialPartition;

        // Cube of *radius* 1 (so 2x2x2m), that gets rescaled by the light range
        BLASHandle aabbPrimitive;
    };
}