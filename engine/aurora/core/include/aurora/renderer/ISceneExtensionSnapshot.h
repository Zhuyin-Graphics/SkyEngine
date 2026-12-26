#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

namespace sky::aurora {

    using SceneExtensionTypeId = uint64_t;

    // Cross-DLL deterministic 64-bit FNV-1a type identifier (zero is reserved as invalid).
    constexpr SceneExtensionTypeId MakeSceneExtensionTypeId(std::string_view qualifiedName) noexcept
    {
        uint64_t hash = 14695981039346656037ull;
        for (const char ch : qualifiedName) {
            hash ^= static_cast<uint8_t>(ch);
            hash *= 1099511628211ull;
        }
        return hash == 0 ? 1ull : hash;
    }

    // Immutable per-frame extension payload owned by FramePacket and shared across Prepare/Pipeline.
    class ISceneExtensionSnapshot {
    public:
        virtual ~ISceneExtensionSnapshot()                       = default;
        virtual SceneExtensionTypeId GetTypeId() const noexcept  = 0;
    };

    template <class Derived, SceneExtensionTypeId TypeId>
    class SceneExtensionSnapshot : public ISceneExtensionSnapshot {
    public:
        static_assert(TypeId != 0, "SceneExtensionTypeId must be nonzero");
        static constexpr SceneExtensionTypeId kTypeId = TypeId;

        SceneExtensionTypeId GetTypeId() const noexcept override
        {
            return kTypeId;
        }
    };

    template <class T>
    const T *CastExtensionSnapshot(const ISceneExtensionSnapshot *snapshot) noexcept
    {
        static_assert(std::is_base_of_v<ISceneExtensionSnapshot, T>, "T must derive from ISceneExtensionSnapshot");
        if (!snapshot || snapshot->GetTypeId() != T::kTypeId) {
            return nullptr;
        }
        return static_cast<const T *>(snapshot);
    }

    template <class T>
    const T *CastExtensionSnapshot(const std::shared_ptr<const ISceneExtensionSnapshot> &snapshot) noexcept
    {
        return CastExtensionSnapshot<T>(snapshot.get());
    }

} // namespace sky::aurora
