//
// Created on 2026/12/20.
//

#pragma once

#include <core/type/Rtti.h>
#include <core/util/FixedString.h>
#include <core/util/Uuid.h>

#include <concepts>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace sky {

    enum class SerializeType : uint8_t { JSON, BIN, END };

    template <typename T>
    struct AssetTraits {
        using DataType                                = std::vector<uint8_t>;
        static constexpr SerializeType SERIALIZE_TYPE = SerializeType::JSON;
    };

    template <FixedString Name>
    struct AssetTag {
        static_assert(Name.Size() > 0, "AssetTag name must not be empty");
        static constexpr std::string_view ASSET_TYPE = Name.View();
    };

    template <FixedString Name>
    struct AssetTraits<AssetTag<Name>> {
        static constexpr std::string_view ASSET_TYPE = Name.View();
    };

    template <typename T>
    concept HasAssetType = requires {
        { AssetTraits<std::remove_cvref_t<T>>::ASSET_TYPE } -> std::convertible_to<std::string_view>;
    };

    // Stable RFC 9562 v5 namespaces for cross-DLL AssetRef<T> and SoftAssetRef<T> runtime TypeInfoRT registeredIds.
    inline constexpr Uuid ASSET_REF_TYPE_NAMESPACE      = Uuid::CreateFromString("A55E72EF-7A1E-5B90-9C4D-1E8F3B6D2A10");
    inline constexpr Uuid SOFT_ASSET_REF_TYPE_NAMESPACE = Uuid::CreateFromString("A55E72EF-50F7-5B90-9C4D-1E8F3B6D2A10");
    inline constexpr Uuid ASSET_REF_EXTENSION_KIND      = Uuid::CreateFromString("A55E72EF-E87E-5D10-8A2C-9F3E4B5C6D70");

    inline Uuid MakeAssetRefTypeId(std::string_view assetType)
    {
        return Uuid::CreateNameV5(ASSET_REF_TYPE_NAMESPACE, assetType);
    }

    inline Uuid MakeSoftAssetRefTypeId(std::string_view assetType)
    {
        return Uuid::CreateNameV5(SOFT_ASSET_REF_TYPE_NAMESPACE, assetType);
    }

    struct AssetRefBase {
        Uuid id{};

        constexpr AssetRefBase() noexcept = default;
        constexpr explicit AssetRefBase(const Uuid &value) noexcept : id(value)
        {
        }

        bool IsValid() const noexcept
        {
            return static_cast<bool>(id);
        }

        explicit operator bool() const noexcept
        {
            return IsValid();
        }

        constexpr const Uuid &GetId() const noexcept
        {
            return id;
        }

        constexpr void Reset() noexcept
        {
            id = {};
        }
    };

    template <typename T>
    struct AssetRef : AssetRefBase {
        using TargetType         = T;
        using BinarySerializable = void;

        constexpr AssetRef() noexcept = default;
        constexpr explicit AssetRef(const Uuid &value) noexcept : AssetRefBase(value)
        {
        }
        constexpr AssetRef(const AssetRef &) noexcept            = default;
        constexpr AssetRef(AssetRef &&) noexcept                 = default;
        constexpr AssetRef &operator=(const AssetRef &) noexcept = default;
        constexpr AssetRef &operator=(AssetRef &&) noexcept      = default;

        template <typename U>
            requires(!std::is_same_v<T, U> && HasAssetType<T> && HasAssetType<U> &&
                     (AssetTraits<T>::ASSET_TYPE == AssetTraits<U>::ASSET_TYPE))
        constexpr AssetRef(const AssetRef<U> &other) noexcept : AssetRefBase(other.id)
        {
        }

        template <typename U>
            requires(!std::is_same_v<T, U> && HasAssetType<T> && HasAssetType<U> &&
                     (AssetTraits<T>::ASSET_TYPE == AssetTraits<U>::ASSET_TYPE))
        constexpr AssetRef &operator=(const AssetRef<U> &other) noexcept
        {
            id = other.id;
            return *this;
        }

        static constexpr std::string_view AssetType() noexcept
            requires HasAssetType<T>
        {
            return AssetTraits<T>::ASSET_TYPE;
        }

        bool operator==(const AssetRef &other) const noexcept
        {
            return id == other.id;
        }

        bool operator!=(const AssetRef &other) const noexcept
        {
            return !(id == other.id);
        }

        constexpr bool operator<(const AssetRef &other) const noexcept
        {
            return id < other.id;
        }
    };

    template <FixedString Name>
    using TaggedAssetRef = AssetRef<AssetTag<Name>>;

    template <typename T>
    struct SoftAssetRef : AssetRefBase {
        using TargetType         = T;
        using BinarySerializable = void;

        constexpr SoftAssetRef() noexcept = default;
        constexpr explicit SoftAssetRef(const Uuid &value) noexcept : AssetRefBase(value)
        {
        }
        constexpr SoftAssetRef(const SoftAssetRef &) noexcept            = default;
        constexpr SoftAssetRef(SoftAssetRef &&) noexcept                 = default;
        constexpr SoftAssetRef &operator=(const SoftAssetRef &) noexcept = default;
        constexpr SoftAssetRef &operator=(SoftAssetRef &&) noexcept      = default;

        template <typename U>
            requires(!std::is_same_v<T, U> && HasAssetType<T> && HasAssetType<U> &&
                     (AssetTraits<T>::ASSET_TYPE == AssetTraits<U>::ASSET_TYPE))
        constexpr SoftAssetRef(const SoftAssetRef<U> &other) noexcept : AssetRefBase(other.id)
        {
        }

        template <typename U>
            requires(!std::is_same_v<T, U> && HasAssetType<T> && HasAssetType<U> &&
                     (AssetTraits<T>::ASSET_TYPE == AssetTraits<U>::ASSET_TYPE))
        constexpr SoftAssetRef &operator=(const SoftAssetRef<U> &other) noexcept
        {
            id = other.id;
            return *this;
        }

        constexpr AssetRef<T> ToStrong() const noexcept
        {
            return AssetRef<T>(id);
        }

        static constexpr std::string_view AssetType() noexcept
            requires HasAssetType<T>
        {
            return AssetTraits<T>::ASSET_TYPE;
        }

        bool operator==(const SoftAssetRef &other) const noexcept
        {
            return id == other.id;
        }

        bool operator!=(const SoftAssetRef &other) const noexcept
        {
            return !(id == other.id);
        }

        constexpr bool operator<(const SoftAssetRef &other) const noexcept
        {
            return id < other.id;
        }
    };

    template <FixedString Name>
    using TaggedSoftAssetRef = SoftAssetRef<AssetTag<Name>>;

    template <typename T>
    struct IsAssetRef : std::false_type {};

    template <typename T>
    struct IsAssetRef<AssetRef<T>> : std::true_type {};

    template <typename T>
    inline constexpr bool IsAssetRefV = IsAssetRef<std::remove_cvref_t<T>>::value;

    template <typename T>
    struct IsSoftAssetRef : std::false_type {};

    template <typename T>
    struct IsSoftAssetRef<SoftAssetRef<T>> : std::true_type {};

    template <typename T>
    inline constexpr bool IsSoftAssetRefV = IsSoftAssetRef<std::remove_cvref_t<T>>::value;

    template <typename T>
    inline constexpr bool IsAnyAssetRefV = IsAssetRefV<T> || IsSoftAssetRefV<T>;

    using ReadAssetRefUuidFn  = const Uuid &(*)(const void *ptr);
    using WriteAssetRefUuidFn = void (*)(void *ptr, const Uuid &id);

    struct AssetRefInfo {
        std::string_view    assetType;
        ReadAssetRefUuidFn  readUuid  = nullptr;
        WriteAssetRefUuidFn writeUuid = nullptr;
        bool                isSoft    = false;
    };

    inline const AssetRefInfo *GetAssetRefInfo(const TypeInfoRT *info) noexcept
    {
        if (info != nullptr && info->extension.kind == ASSET_REF_EXTENSION_KIND) {
            return static_cast<const AssetRefInfo *>(info->extension.data);
        }
        return nullptr;
    }

    template <typename T>
    struct TypeExtensionTraits<AssetRef<T>> {
        static constexpr bool HAS_EXTENSION = true;

        static TypeExtension GetExtension()
        {
            static_assert(HasAssetType<T>, "AssetRef<T> target must specialize AssetTraits<T> or use AssetTag<\"...\">");
            static const AssetRefInfo info{
                AssetTraits<T>::ASSET_TYPE,
                [](const void *ptr) -> const Uuid & {
                    return ptr != nullptr ? static_cast<const AssetRef<T> *>(ptr)->id : Uuid::GetEmpty();
                },
                [](void *ptr, const Uuid &id) {
                    if (ptr != nullptr) {
                        static_cast<AssetRef<T> *>(ptr)->id = id;
                    }
                },
                false,
            };
            return TypeExtension{ASSET_REF_EXTENSION_KIND, &info};
        }

        static std::string DefaultName()
        {
            static_assert(HasAssetType<T>, "AssetRef<T> target must specialize AssetTraits<T> or use AssetTag<\"...\">");
            return "AssetRef<" + std::string(AssetTraits<T>::ASSET_TYPE) + ">";
        }

        static Uuid DefaultRegisteredId()
        {
            static_assert(HasAssetType<T>, "AssetRef<T> target must specialize AssetTraits<T> or use AssetTag<\"...\">");
            return MakeAssetRefTypeId(AssetTraits<T>::ASSET_TYPE);
        }
    };

    template <typename T>
    struct TypeExtensionTraits<SoftAssetRef<T>> {
        static constexpr bool HAS_EXTENSION = true;

        static TypeExtension GetExtension()
        {
            static_assert(HasAssetType<T>, "SoftAssetRef<T> target must specialize AssetTraits<T> or use AssetTag<\"...\">");
            static const AssetRefInfo info{
                AssetTraits<T>::ASSET_TYPE,
                [](const void *ptr) -> const Uuid & {
                    return ptr != nullptr ? static_cast<const SoftAssetRef<T> *>(ptr)->id : Uuid::GetEmpty();
                },
                [](void *ptr, const Uuid &id) {
                    if (ptr != nullptr) {
                        static_cast<SoftAssetRef<T> *>(ptr)->id = id;
                    }
                },
                true,
            };
            return TypeExtension{ASSET_REF_EXTENSION_KIND, &info};
        }

        static std::string DefaultName()
        {
            static_assert(HasAssetType<T>, "SoftAssetRef<T> target must specialize AssetTraits<T> or use AssetTag<\"...\">");
            return "SoftAssetRef<" + std::string(AssetTraits<T>::ASSET_TYPE) + ">";
        }

        static Uuid DefaultRegisteredId()
        {
            static_assert(HasAssetType<T>, "SoftAssetRef<T> target must specialize AssetTraits<T> or use AssetTag<\"...\">");
            return MakeSoftAssetRefTypeId(AssetTraits<T>::ASSET_TYPE);
        }
    };

    static_assert(sizeof(AssetRefBase) == sizeof(Uuid));
    static_assert(std::is_standard_layout_v<AssetRefBase>);
    static_assert(std::is_trivially_copyable_v<AssetRefBase>);
    static_assert(sizeof(TaggedAssetRef<"Check">) == sizeof(Uuid));
    static_assert(std::is_standard_layout_v<TaggedAssetRef<"Check">>);
    static_assert(std::is_trivially_copyable_v<TaggedAssetRef<"Check">>);
    static_assert(sizeof(TaggedSoftAssetRef<"Check">) == sizeof(Uuid));
    static_assert(std::is_standard_layout_v<TaggedSoftAssetRef<"Check">>);
    static_assert(std::is_trivially_copyable_v<TaggedSoftAssetRef<"Check">>);

} // namespace sky

namespace std {

    template <typename T>
    struct hash<sky::AssetRef<T>> {
        size_t operator()(const sky::AssetRef<T> &ref) const noexcept
        {
            return std::hash<sky::Uuid>{}(ref.id);
        }
    };

    template <typename T>
    struct hash<sky::SoftAssetRef<T>> {
        size_t operator()(const sky::SoftAssetRef<T> &ref) const noexcept
        {
            return std::hash<sky::Uuid>{}(ref.id);
        }
    };

} // namespace std
