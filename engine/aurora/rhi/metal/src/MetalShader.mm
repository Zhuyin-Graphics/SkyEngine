//
// Created on 2026/04/02.
//

#include <MetalShader.h>

#include "MetalLimits.h"
#include "MetalMSLSlots.h"
#include "MetalUtils.h"
#include <MetalDevice.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

static const char *TAG = "AuroraMetal";

namespace sky::aurora {

    MetalShaderFunction::MetalShaderFunction(MetalDevice &dev) : device(dev)
    {
    }

    MetalShaderFunction::~MetalShaderFunction()
    {
        if (function != nullptr) {
            (void)(__bridge_transfer id<MTLFunction>)function;
            function = nullptr;
        }
        if (library != nullptr) {
            (void)(__bridge_transfer id<MTLLibrary>)library;
            library = nullptr;
        }
    }

    bool MetalShaderFunction::Init(const Descriptor &desc)
    {
        std::string message;
        if (!InitArtifact(desc, API::METAL, message)) {
            LOG_E(TAG, "%s", message.c_str());
            return false;
        }
        const auto &bytes = artifact->data;
        if (@available(macOS 11.0, iOS 14.0, *)) {
        } else {
            LOG_E(TAG, "Metal 2.3 shader artifacts require macOS 11 or iOS 14");
            return false;
        }
        auto *metalDevice = (__bridge id<MTLDevice>)device.GetNativeDevice();
        if (metalDevice == nil) {
            LOG_E(TAG, "invalid Metal device for shader creation");
            return false;
        }

        NSError       *error            = nil;
        id<MTLLibrary> metalLibrary     = nil;
        const auto     format           = artifact->identity.environment.codeFormat;
        const bool     isMetallib       = format == ShaderCodeFormat::METALLIB;
        const bool     hasMetallibMagic = bytes.size() >= 4 && memcmp(bytes.data(), "MTLB", 4) == 0;
        if ((format != ShaderCodeFormat::MSL_SOURCE && !isMetallib) || isMetallib != hasMetallibMagic) {
            LOG_E(TAG, "Metal payload does not match its explicit artifact code format");
            return false;
        }
        if (isMetallib) {
            dispatch_data_t data = dispatch_data_create(bytes.data(), bytes.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            metalLibrary         = [metalDevice newLibraryWithData:data error:&error];
        } else {
            NSString *source = [[NSString alloc] initWithBytes:bytes.data() length:bytes.size() encoding:NSUTF8StringEncoding];
            if (source == nil) {
                LOG_E(TAG, "failed to decode MSL source");
                return false;
            }
            MTLCompileOptions *options = [[MTLCompileOptions alloc] init];
            if (@available(macOS 11.0, iOS 14.0, *))
                options.languageVersion = MTLLanguageVersion2_3;
            metalLibrary = [metalDevice newLibraryWithSource:source options:options error:&error];
        }
        if (metalLibrary == nil) {
            const char *message = error != nil ? [[error localizedDescription] UTF8String] : "unknown";
            LOG_E(TAG, "library creation failed: %s", message);
            return false;
        }

        NSString *entryName     = [NSString stringWithUTF8String:artifact->identity.nativeEntry.c_str()];
        auto     *metalFunction = [metalLibrary newFunctionWithName:entryName];
        if (metalFunction == nil) {
            LOG_E(TAG, "failed to find Metal entry point '%s'", artifact->identity.nativeEntry.c_str());
            return false;
        }
        const auto nativeType = [metalFunction functionType];
        if ((desc.stage != ShaderStageFlagBit::VS || nativeType != MTLFunctionTypeVertex) &&
            (desc.stage != ShaderStageFlagBit::FS || nativeType != MTLFunctionTypeFragment) &&
            (desc.stage != ShaderStageFlagBit::CS || nativeType != MTLFunctionTypeKernel)) {
            LOG_E(TAG, "Metal entry point has an incompatible shader stage");
            return false;
        }
        stage    = desc.stage;
        library  = (__bridge_retained void *)metalLibrary;
        function = (__bridge_retained void *)metalFunction;
        return true;
    }

    bool MetalShaderFunction::InitSpecialization(const MetalShaderFunction &source, const ShaderSpecialization &values)
    {
        @autoreleasepool {
            if (source.GetDevice() != &device || !source.library || !source.function)
                return false;
            const auto                      nativeSource = (__bridge id<MTLFunction>)source.function;
            std::map<uint32_t, MTLDataType> types;
            for (MTLFunctionConstant *constant in nativeSource.functionConstantsDictionary.allValues)
                types.emplace(static_cast<uint32_t>(constant.index), constant.type);
            auto *constants = [[MTLFunctionConstantValues alloc] init];
            for (const auto &entry : values.entries) {
                if (entry.stage != source.GetArtifact()->identity.stage)
                    continue;
                const auto type = types.find(entry.id);
                if (type == types.end())
                    continue;
                switch (type->second) {
                case MTLDataTypeBool: {
                    const bool value = entry.value != 0;
                    [constants setConstantValue:&value type:MTLDataTypeBool atIndex:entry.id];
                    break;
                }
                case MTLDataTypeInt: {
                    int32_t value;
                    std::memcpy(&value, &entry.value, sizeof(value));
                    [constants setConstantValue:&value type:MTLDataTypeInt atIndex:entry.id];
                    break;
                }
                case MTLDataTypeUInt: {
                    const uint32_t value = entry.value;
                    [constants setConstantValue:&value type:MTLDataTypeUInt atIndex:entry.id];
                    break;
                }
                default: return false;
                }
            }
            const auto nativeLibrary = (__bridge id<MTLLibrary>)source.library;
            NSError   *error         = nil;
            const auto native        = [nativeLibrary newFunctionWithName:nativeSource.name constantValues:constants error:&error];
            if (!native || native.functionType != nativeSource.functionType) {
                LOG_E(TAG, "Metal function specialization failed: %s", error ? error.localizedDescription.UTF8String : "invalid native function");
                return false;
            }
            artifact = source.GetArtifact();
            stage    = source.stage;
            library  = (__bridge_retained void *)nativeLibrary;
            function = (__bridge_retained void *)native;
            return true;
        }
    }

    bool MetalShader::SpecializeFunctions()
    {
        @autoreleasepool {
            const auto specialize = [&](CounterPtr<MetalShaderFunction> &source) {
                if (!source)
                    return true;
                const auto native = (__bridge id<MTLFunction>)source->GetNativeHandle();
                for (const auto &entry : specialization.entries) {
                    if (entry.stage != source->GetArtifact()->identity.stage)
                        continue;
                    for (MTLFunctionConstant *constant in native.functionConstantsDictionary.allValues) {
                        if (constant.index != entry.id)
                            continue;
                        const auto expected = entry.type == ShaderVariantType::BOOL ? MTLDataTypeBool :
                                              entry.type == ShaderVariantType::INT32 ? MTLDataTypeInt : MTLDataTypeUInt;
                        if (constant.type != expected) {
                            LOG_E(TAG, "Metal function constant type differs from the stage artifact");
                            return false;
                        }
                    }
                }
                if (native.functionConstantsDictionary.count == 0)
                    return true;
                CounterPtr<MetalShaderFunction> prepared = new MetalShaderFunction(device);
                if (!prepared->InitSpecialization(*source, specialization))
                    return false;
                source = std::move(prepared);
                return true;
            };
            return specialize(vertexFunction) && specialize(fragmentFunction) && specialize(computeFunction);
        }
    }

    const Device *MetalShaderFunction::GetDevice() const noexcept
    {
        return &device;
    }

    const Device *MetalShader::GetDevice() const noexcept
    {
        return &device;
    }

    MetalShader::MetalShader(MetalDevice &dev) : device(dev)
    {
    }

    bool MetalShader::Init(const Descriptor &desc)
    {
        std::string message;
        if (!BuildShaderProgramReflection(desc, device, reflection, message)) {
            LOG_E(TAG, "%s", message.c_str());
            return false;
        }
        if (!InitParameterTable(desc, message)) {
            LOG_E(TAG, "%s", message.c_str());
            return false;
        }
        if (desc.specialization != nullptr) {
            specialization = *desc.specialization;
        }

        pushConstantSize  = 0;
        pushConstantSlots = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
        for (const auto &range : reflection.pushConstants) {
            if (!range.size || (range.offset % 4u) != 0u || (range.size % 4u) != 0u || range.offset > 128u || range.size > 128u - range.offset) {
                LOG_E(TAG, "invalid Metal push constant range");
                return false;
            }
            pushConstantSize = std::max(pushConstantSize, range.offset + range.size);
        }
        MetalMSLBindingPlan bindingPlan;
        if (!BuildMetalMSLBindingPlan(reflection, bindingPlan, message)) {
            LOG_E(TAG, "%s", message.c_str());
            return false;
        }
        const auto stageUsesBufferSlot = [&](uint32_t stageIndex, uint32_t slot) {
            for (const auto &[setIdx, setPlan] : bindingPlan.sets) {
                (void)setIdx;
                for (const auto &[logicalBinding, nativeSlot] : setPlan.stages[stageIndex].buffer) {
                    (void)logicalBinding;
                    if (nativeSlot == slot)
                        return true;
                }
            }
            return false;
        };
        const ShaderStageFlagBit stageBits[3] = {ShaderStageFlagBit::VS, ShaderStageFlagBit::FS, ShaderStageFlagBit::CS};
        for (const auto &range : reflection.pushConstants) {
            for (uint32_t stageIndex = 0; stageIndex < 3u; ++stageIndex) {
                if (!range.stageFlags.TestBit(stageBits[stageIndex]))
                    continue;
                uint32_t resolvedSlot = UINT32_MAX;
                if (range.nativeRegister != UINT32_MAX) {
                    const uint32_t limit =
                        stageIndex == 0u ? METAL_BINDLESS_VS_RESOURCE_BUFFER_SLOT : METAL_BINDLESS_FS_CS_RESOURCE_BUFFER_SLOT;
                    if (range.nativeRegister >= limit || stageUsesBufferSlot(stageIndex, range.nativeRegister)) {
                        LOG_E(TAG, "Metal push constant slot %u is out of range or collides with a buffer/bindless slot", range.nativeRegister);
                        return false;
                    }
                    resolvedSlot = range.nativeRegister;
                } else {
                    if (!reflection.nativeBindings.empty()) {
                        LOG_E(TAG, "Metal push constant range requires an explicit native buffer slot");
                        return false;
                    }
                    resolvedSlot = bindingPlan.stages[stageIndex].PushConstantSlot();
                }
                if (pushConstantSlots[stageIndex] != UINT32_MAX && pushConstantSlots[stageIndex] != resolvedSlot) {
                    LOG_E(TAG, "Conflicting Metal push constant slots on one stage");
                    return false;
                }
                pushConstantSlots[stageIndex] = resolvedSlot;
            }
        }

        // Descriptor::vs/ps and ::cs alias the same union storage; the graphics
        // case is the one with a fragment shader (same convention as Vulkan).
        if (desc.ps != nullptr) {
            if (desc.vs == nullptr || desc.vs->GetDevice() != &device || desc.ps->GetDevice() != &device) {
                LOG_E(TAG, "graphics functions must belong to the shader device");
                return false;
            }
            vertexFunction   = static_cast<MetalShaderFunction *>(desc.vs);
            fragmentFunction = static_cast<MetalShaderFunction *>(desc.ps);
            if (vertexFunction->GetStage() != ShaderStageFlagBit::VS || fragmentFunction->GetStage() != ShaderStageFlagBit::FS) {
                LOG_E(TAG, "graphics functions have incompatible stages");
                return false;
            }
            const auto &vertex   = bindingPlan.stages[0];
            const auto &fragment = bindingPlan.stages[1];
            bufferSlotCount      = vertex.bufferCount;
            if (pushConstantSlots[0] != UINT32_MAX)
                bufferSlotCount = std::max(bufferSlotCount, pushConstantSlots[0] + 1u);
            uint32_t fragmentBufferSlots = fragment.bufferCount;
            if (pushConstantSlots[1] != UINT32_MAX)
                fragmentBufferSlots = std::max(fragmentBufferSlots, pushConstantSlots[1] + 1u);
            if (bufferSlotCount > METAL_BINDLESS_VS_RESOURCE_BUFFER_SLOT || fragmentBufferSlots > METAL_BINDLESS_FS_CS_RESOURCE_BUFFER_SLOT) {
                LOG_E(TAG, "invalid graphics resource slots or vertex/bindless buffer slot collision");
                return false;
            }
            pushConstantSlot = pushConstantSlots[0] != UINT32_MAX   ? pushConstantSlots[0]
                               : pushConstantSlots[1] != UINT32_MAX ? pushConstantSlots[1]
                                                                    : vertex.PushConstantSlot();
            resourceSetPlans = std::move(bindingPlan.sets);
            return SpecializeFunctions();
        }
        if (desc.cs == nullptr || desc.cs->GetDevice() != &device) {
            LOG_E(TAG, "compute function must belong to the shader device");
            return false;
        }
        computeFunction     = static_cast<MetalShaderFunction *>(desc.cs);
        const auto &compute = bindingPlan.stages[2];
        bufferSlotCount     = compute.bufferCount;
        if (pushConstantSlots[2] != UINT32_MAX)
            bufferSlotCount = std::max(bufferSlotCount, pushConstantSlots[2] + 1u);
        if (computeFunction->GetStage() != ShaderStageFlagBit::CS || bufferSlotCount > METAL_BINDLESS_FS_CS_RESOURCE_BUFFER_SLOT) {
            LOG_E(TAG, "invalid compute function or bindless buffer slot collision");
            return false;
        }
        pushConstantSlot = pushConstantSlots[2] != UINT32_MAX ? pushConstantSlots[2] : compute.PushConstantSlot();
        resourceSetPlans = std::move(bindingPlan.sets);
        return SpecializeFunctions();
    }

} // namespace sky::aurora
