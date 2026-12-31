#include <softbody/assets/SoftBodyAsset.h>

#include <core/archive/MemoryStreamArchive.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <softbody/assets/SoftBodyComponentData.h>

#include <algorithm>
#include <set>
#include <utility>

namespace sky::softbody {
    namespace {
        constexpr uint32_t MAGIC                = 0x31424653;
        constexpr uint32_t MAX_CONSTRAINTS      = 262144;
        constexpr uint32_t MAX_CONTROL_ID_BYTES = 256;
        constexpr uint64_t MIN_VERTEX_BYTES     = sizeof(float) * 7 + sizeof(uint32_t) * 2;
        constexpr uint64_t EDGE_BYTES           = sizeof(uint32_t) * 2 + sizeof(float);
        constexpr uint64_t TETRAHEDRON_BYTES    = sizeof(uint32_t) * 4 + sizeof(float);
        constexpr uint64_t FACE_BYTES           = sizeof(uint32_t) * 3;
        constexpr uint64_t ROOT_FOLLOW_BYTES    = sizeof(uint32_t) + sizeof(float);

        phy::PhysicsStatus Invalid(const char *message)
        {
            return {phy::PhysicsError::InvalidArgument, message};
        }
    } // namespace

    phy::PhysicsStatus ValidateSoftBodyAsset(const SoftBodyAssetData &data)
    {
        if ((data.version != 1 && data.version != 2) ||
            static_cast<uint32_t>(data.normalPolicy) >= static_cast<uint32_t>(SoftBodyNormalPolicy::END) ||
            (data.version == 1 && data.normalPolicy != SoftBodyNormalPolicy::TetGradient) || !data.mesh || !data.skin || !data.skeleton ||
            data.mesh == data.skin || data.mesh == data.skeleton || data.skin == data.skeleton || !data.skeletonLayout)
            return Invalid("Invalid soft body product identities or schema");
        const auto &body = data.body;
        if (body.transform.translation != VEC3_ZERO || body.transform.scale != VEC3_ONE || body.transform.rotation.x != 0 ||
            body.transform.rotation.y != 0 || body.transform.rotation.z != 0 || body.transform.rotation.w != 1)
            return Invalid("Soft body product root must be identity");
        const auto &mesh = body.mesh;
        if (mesh.vertices.size() > MAX_SOFT_BODY_PARTICLES || data.controlIds.size() != mesh.vertices.size() || mesh.tetrahedra.empty() ||
            mesh.edges.size() > MAX_CONSTRAINTS || mesh.faces.size() > MAX_CONSTRAINTS || mesh.tetrahedra.size() > MAX_CONSTRAINTS)
            return Invalid("Soft body product exceeds the bone or topology budget");
        if (const auto status = phy::ValidateSoftBodyDesc(body); !status)
            return status;
        std::set<std::string> ids;
        for (const auto &id : data.controlIds)
            if (id.empty() || id.size() > MAX_CONTROL_ID_BYTES || id.find('\0') != std::string::npos || !ids.insert(id).second)
                return Invalid("Soft body control identities must be nonempty and unique");
        std::vector<bool> supported(mesh.vertices.size());
        for (const auto &tet : mesh.tetrahedra)
            for (const auto index : tet.vertices)
                supported[index] = true;
        if (std::find(supported.begin(), supported.end(), false) != supported.end())
            return Invalid("Every control requires a tetrahedral normal neighbourhood");
        return {};
    }

    void SoftBodyAssetData::Save(BinaryOutputArchive &archive) const
    {
        if (!ValidateSoftBodyAsset(*this)) {
            archive.Invalidate();
            return;
        }
        archive.SaveValue(MAGIC);
        archive.SaveValue(version);
        archive.SaveValue(reinterpret_cast<const char *>(mesh.data), sizeof(mesh.data));
        archive.SaveValue(reinterpret_cast<const char *>(skin.data), sizeof(skin.data));
        archive.SaveValue(reinterpret_cast<const char *>(skeleton.data), sizeof(skeleton.data));
        archive.SaveValue(skeletonLayout);

        archive.SaveValue(body.filter.group);
        archive.SaveValue(body.filter.mask);
        archive.SaveValue(body.solverIterations);
        archive.SaveValue(body.pressure);
        archive.SaveValue(body.gravityFactor);
        archive.SaveValue(body.linearDamping);
        archive.SaveValue(body.maxLinearVelocity);
        archive.SaveValue(body.vertexRadius);
        archive.SaveValue(body.friction);
        archive.SaveValue(body.restitution);
        archive.SaveValue(static_cast<uint32_t>(body.allowSleeping ? 1u : 0u));

        archive.SaveValue(static_cast<uint32_t>(body.mesh.vertices.size()));
        for (size_t i = 0; i < body.mesh.vertices.size(); ++i) {
            const auto &v = body.mesh.vertices[i];
            SaveVec3(archive, v.position);
            SaveVec3(archive, v.velocity);
            archive.SaveValue(v.inverseMass);
            archive.SaveValue(static_cast<uint32_t>(v.mode));
            archive.SaveValue(controlIds[i]);
        }

        archive.SaveValue(static_cast<uint32_t>(body.mesh.edges.size()));
        for (const auto &e : body.mesh.edges) {
            archive.SaveValue(e.vertices[0]);
            archive.SaveValue(e.vertices[1]);
            archive.SaveValue(e.compliance);
        }

        archive.SaveValue(static_cast<uint32_t>(body.mesh.tetrahedra.size()));
        for (const auto &t : body.mesh.tetrahedra) {
            archive.SaveValue(t.vertices[0]);
            archive.SaveValue(t.vertices[1]);
            archive.SaveValue(t.vertices[2]);
            archive.SaveValue(t.vertices[3]);
            archive.SaveValue(t.compliance);
        }

        archive.SaveValue(static_cast<uint32_t>(body.mesh.faces.size()));
        for (const auto &f : body.mesh.faces) {
            archive.SaveValue(f[0]);
            archive.SaveValue(f[1]);
            archive.SaveValue(f[2]);
        }

        archive.SaveValue(static_cast<uint32_t>(body.rootFollow.size()));
        for (const auto &follow : body.rootFollow) {
            archive.SaveValue(follow.vertex);
            archive.SaveValue(follow.compliance);
        }

        if (version >= 2u) {
            archive.SaveValue(static_cast<uint32_t>(normalPolicy));
        }
    }

    void SoftBodyAssetData::Load(BinaryInputArchive &archive)
    {
        const uint64_t initialBytes = archive.GetRemainingBytes();
        if (!archive.IsValid() || initialBytes > MAX_SOFT_BODY_PRODUCT_BYTES) {
            archive.Invalidate();
            return;
        }

        SoftBodyAssetData candidate;
        candidate.normalPolicy = SoftBodyNormalPolicy::TetGradient;
        uint32_t magic         = 0;
        archive.LoadValue(magic);
        archive.LoadValue(candidate.version);
        if (!archive.IsValid() || magic != MAGIC || (candidate.version != 1u && candidate.version != 2u)) {
            archive.Invalidate();
            return;
        }

        archive.LoadValue(reinterpret_cast<char *>(candidate.mesh.data), sizeof(candidate.mesh.data));
        archive.LoadValue(reinterpret_cast<char *>(candidate.skin.data), sizeof(candidate.skin.data));
        archive.LoadValue(reinterpret_cast<char *>(candidate.skeleton.data), sizeof(candidate.skeleton.data));
        archive.LoadValue(candidate.skeletonLayout);

        auto    &b        = candidate.body;
        uint32_t sleeping = 0;
        archive.LoadValue(b.filter.group);
        archive.LoadValue(b.filter.mask);
        archive.LoadValue(b.solverIterations);
        archive.LoadValue(b.pressure);
        archive.LoadValue(b.gravityFactor);
        archive.LoadValue(b.linearDamping);
        archive.LoadValue(b.maxLinearVelocity);
        archive.LoadValue(b.vertexRadius);
        archive.LoadValue(b.friction);
        archive.LoadValue(b.restitution);
        archive.LoadValue(sleeping);
        if (!archive.IsValid() || sleeping > 1u) {
            archive.Invalidate();
            return;
        }
        b.allowSleeping = (sleeping != 0u);

        uint32_t vertexCount = 0;
        if (!archive.LoadCheckedCount(vertexCount, MAX_SOFT_BODY_PARTICLES, MIN_VERTEX_BYTES)) {
            return;
        }
        b.mesh.vertices.resize(vertexCount);
        candidate.controlIds.resize(vertexCount);
        for (size_t i = 0; i < vertexCount; ++i) {
            auto    &v    = b.mesh.vertices[i];
            uint32_t mode = 0;
            LoadVec3(archive, v.position);
            LoadVec3(archive, v.velocity);
            archive.LoadValue(v.inverseMass);
            archive.LoadValue(mode);
            if (!archive.IsValid() || mode >= static_cast<uint32_t>(phy::SoftBodyAttachmentMode::END) ||
                !archive.LoadStringBounded(candidate.controlIds[i], MAX_CONTROL_ID_BYTES)) {
                archive.Invalidate();
                return;
            }
            v.mode = static_cast<phy::SoftBodyAttachmentMode>(mode);
        }

        uint32_t edgeCount = 0;
        if (!archive.LoadCheckedCount(edgeCount, MAX_CONSTRAINTS, EDGE_BYTES)) {
            return;
        }
        b.mesh.edges.resize(edgeCount);
        for (auto &e : b.mesh.edges) {
            archive.LoadValue(e.vertices[0]);
            archive.LoadValue(e.vertices[1]);
            archive.LoadValue(e.compliance);
            if (!archive.IsValid()) {
                return;
            }
        }

        uint32_t tetCount = 0;
        if (!archive.LoadCheckedCount(tetCount, MAX_CONSTRAINTS, TETRAHEDRON_BYTES)) {
            return;
        }
        b.mesh.tetrahedra.resize(tetCount);
        for (auto &t : b.mesh.tetrahedra) {
            archive.LoadValue(t.vertices[0]);
            archive.LoadValue(t.vertices[1]);
            archive.LoadValue(t.vertices[2]);
            archive.LoadValue(t.vertices[3]);
            archive.LoadValue(t.compliance);
            if (!archive.IsValid()) {
                return;
            }
        }

        uint32_t faceCount = 0;
        if (!archive.LoadCheckedCount(faceCount, MAX_CONSTRAINTS, FACE_BYTES)) {
            return;
        }
        b.mesh.faces.resize(faceCount);
        for (auto &f : b.mesh.faces) {
            archive.LoadValue(f[0]);
            archive.LoadValue(f[1]);
            archive.LoadValue(f[2]);
            if (!archive.IsValid()) {
                return;
            }
        }

        uint32_t followCount = 0;
        if (!archive.LoadCheckedCount(followCount, static_cast<uint32_t>(b.mesh.vertices.size()), ROOT_FOLLOW_BYTES)) {
            return;
        }
        b.rootFollow.resize(followCount);
        for (auto &follow : b.rootFollow) {
            archive.LoadValue(follow.vertex);
            archive.LoadValue(follow.compliance);
            if (!archive.IsValid()) {
                return;
            }
        }

        if (candidate.version >= 2u) {
            uint32_t policy = 0;
            archive.LoadValue(policy);
            if (!archive.IsValid() || policy >= static_cast<uint32_t>(SoftBodyNormalPolicy::END)) {
                archive.Invalidate();
                return;
            }
            candidate.normalPolicy = static_cast<SoftBodyNormalPolicy>(policy);
        }

        if (!archive.IsValid() || archive.GetRemainingBytes() != 0u || !ValidateSoftBodyAsset(candidate)) {
            archive.Invalidate();
            return;
        }
        *this = std::move(candidate);
    }

    phy::PhysicsStatus EncodeSoftBodyAsset(const SoftBodyAssetData &data, std::vector<uint8_t> &out)
    {
        if (const auto status = ValidateSoftBodyAsset(data); !status) {
            return status;
        }
        OMemoryArchive      stream;
        BinaryOutputArchive archive(stream);
        data.Save(archive);
        if (!archive.IsValid() || stream.Size() > MAX_SOFT_BODY_PRODUCT_BYTES) {
            return Invalid("Soft body product is too large");
        }
        const auto *raw = reinterpret_cast<const uint8_t *>(stream.Data());
        out.assign(raw, raw + stream.Size());
        return {};
    }

    phy::PhysicsStatus DecodeSoftBodyAsset(std::span<const uint8_t> bytes, SoftBodyAssetData &out)
    {
        if (bytes.size() > MAX_SOFT_BODY_PRODUCT_BYTES) {
            return Invalid("Soft body product is too large");
        }
        IMemoryArchive    stream(bytes.data(), bytes.size());
        BinaryInputArchive archive(stream);
        SoftBodyAssetData candidate;
        candidate.Load(archive);
        if (!archive.IsValid()) {
            return Invalid("Invalid or truncated soft body product");
        }
        out = std::move(candidate);
        return {};
    }

    void SoftBodyAssetData::Reflect(SerializationContext *context)
    {
        context->Register<SoftBodyAssetData>("SoftBodyAssetData")
            .BinLoad<&SoftBodyAssetData::Load>()
            .BinSave<&SoftBodyAssetData::Save>();
    }

    void RegisterSoftBodyAssets()
    {
        auto *context = SerializationContext::Get();
        SoftBodyAssetData::Reflect(context);
        context->Register<SoftBodyComponentData>("SoftBodyComponentData")
            .Member<&SoftBodyComponentData::rig>("rig");
        const bool registered = ComponentFactory::Get()->RegisterPersistentDataType<SoftBodyComponentData>("SoftBodyComponent");
        SKY_ASSERT(registered);
        (void)registered;
        AssetManager::Get()->RegisterAssetHandler<SoftBodyAsset>();
    }
} // namespace sky::softbody
