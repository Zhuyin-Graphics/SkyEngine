#include <animation/assets/AnimationAsset.h>

#include <animation/assets/SkeletonAsset.h>
#include <animation/core/AnimationMath.h>
#include <framework/asset/AssetBulkCodec.h>
#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_set>

namespace sky::animation {

    namespace {
        bool LoadCheckedString(BinaryInputArchive &ar, std::string &out, uint32_t maxLen = 4096u, bool allowEmpty = false)
        {
            std::string candidate;
            if (!ar.LoadStringBounded(candidate, maxLen) || (!allowEmpty && candidate.empty()) ||
                candidate.find('\0') != std::string::npos) {
                ar.Invalidate();
                return false;
            }
            out = std::move(candidate);
            return true;
        }

        bool AppendBytes(std::vector<uint8_t> &bulk, const void *src, size_t bytes, AnimBulkSlice &outSlice)
        {
            if (bytes == 0) {
                outSlice = {0, 0};
                return true;
            }
            uint64_t offset = 0;
            uint64_t size   = 0;
            const auto span = std::span<const uint8_t>(static_cast<const uint8_t *>(src), bytes);
            if (!AppendBulkBytes(bulk, span, offset, size, 4u)) {
                outSlice = {0, 0};
                return false;
            }
            constexpr uint64_t kMaxU32 = std::numeric_limits<uint32_t>::max();
            if (offset > kMaxU32 || size > kMaxU32 || offset > kMaxU32 - size) {
                outSlice = {0, 0};
                return false;
            }
            outSlice.offset = static_cast<uint32_t>(offset);
            outSlice.size   = static_cast<uint32_t>(size);
            return true;
        }

        template <typename T>
        bool ReadSliceVec(const std::shared_ptr<Asset<AnimationClip>> &asset, const AnimBulkSlice &slice, std::vector<T> &out)
        {
            out.clear();
            if (slice.size == 0) {
                return true;
            }
            if ((slice.size % sizeof(T)) != 0) {
                return false;
            }
            std::vector<uint8_t> bytes;
            if (!ReadBulkExact(*asset, slice.offset, slice.size, bytes)) {
                return false;
            }
            out.resize(slice.size / sizeof(T));
            std::memcpy(out.data(), bytes.data(), slice.size);
            return true;
        }

        bool ParseOptionalUuidString(std::string_view text, Uuid &out)
        {
            out = {};
            if (text.empty() || text == Uuid{}.ToString()) {
                return true;
            }
            out = Uuid::CreateFromString(text);
            return static_cast<bool>(out);
        }

        const char *InterpToStr(AnimInterpolation interp) noexcept
        {
            switch (interp) {
            case AnimInterpolation::Linear:      return "Linear";
            case AnimInterpolation::Step:        return "Step";
            case AnimInterpolation::CubicSpline: return "CubicSpline";
            case AnimInterpolation::END:         break;
            }
            return "Linear";
        }

        bool ParseInterp(std::string_view s, AnimInterpolation &out) noexcept
        {
            if (s == "Linear" || s == "LINEAR") { out = AnimInterpolation::Linear; return true; }
            if (s == "Step" || s == "STEP")     { out = AnimInterpolation::Step;   return true; }
            if (s == "CubicSpline" || s == "CUBIC_SPLINE") { out = AnimInterpolation::CubicSpline; return true; }
            return false;
        }

        void SaveTransformBin(BinaryOutputArchive &ar, const Transform &tr)
        {
            SaveVec3(ar, tr.translation);
            SaveVec3(ar, tr.scale);
            ar.SaveValue(tr.rotation.x);
            ar.SaveValue(tr.rotation.y);
            ar.SaveValue(tr.rotation.z);
            ar.SaveValue(tr.rotation.w);
        }

        bool LoadTransformBin(BinaryInputArchive &ar, Transform &tr)
        {
            LoadVec3(ar, tr.translation);
            LoadVec3(ar, tr.scale);
            ar.LoadValue(tr.rotation.x);
            ar.LoadValue(tr.rotation.y);
            ar.LoadValue(tr.rotation.z);
            ar.LoadValue(tr.rotation.w);
            return ar.IsValid() && IsFiniteTransform(tr);
        }

        bool ParseJsonTransformObj(const rapidjson::Value &obj, Transform &out, std::string &err)
        {
            if (!obj.IsObject()) {
                err = "localOffset must be object";
                return false;
            }
            Transform tr = Transform::GetIdentity();
            if (obj.HasMember("translation")) {
                const auto &v = obj["translation"];
                if (!v.IsArray() || v.Size() != 3 || !v[0].IsNumber() || !v[1].IsNumber() || !v[2].IsNumber()) {
                    err = "localOffset.translation must be [x,y,z]";
                    return false;
                }
                tr.translation = {static_cast<float>(v[0].GetDouble()), static_cast<float>(v[1].GetDouble()), static_cast<float>(v[2].GetDouble())};
            }
            if (obj.HasMember("scale")) {
                const auto &v = obj["scale"];
                if (!v.IsArray() || v.Size() != 3 || !v[0].IsNumber() || !v[1].IsNumber() || !v[2].IsNumber()) {
                    err = "localOffset.scale must be [x,y,z]";
                    return false;
                }
                tr.scale = {static_cast<float>(v[0].GetDouble()), static_cast<float>(v[1].GetDouble()), static_cast<float>(v[2].GetDouble())};
            }
            if (obj.HasMember("eulerDeg")) {
                const auto &v = obj["eulerDeg"];
                if (!v.IsArray() || v.Size() != 3 || !v[0].IsNumber() || !v[1].IsNumber() || !v[2].IsNumber()) {
                    err = "localOffset.eulerDeg must be [x,y,z]";
                    return false;
                }
                tr.rotation.FromEulerYZX({static_cast<float>(v[0].GetDouble()), static_cast<float>(v[1].GetDouble()), static_cast<float>(v[2].GetDouble())});
            } else if (obj.HasMember("rotation")) {
                const auto &v = obj["rotation"];
                if (!v.IsArray() || v.Size() != 4 || !v[0].IsNumber() || !v[1].IsNumber() || !v[2].IsNumber() || !v[3].IsNumber()) {
                    err = "localOffset.rotation must be [x,y,z,w]";
                    return false;
                }
                tr.rotation = Quaternion(static_cast<float>(v[3].GetDouble()), static_cast<float>(v[0].GetDouble()),
                                         static_cast<float>(v[1].GetDouble()), static_cast<float>(v[2].GetDouble()));
                if (!IsFiniteQuat(tr.rotation) || tr.rotation.Dot(tr.rotation) <= 1e-8f) {
                    err = "localOffset.rotation must be non-zero finite quaternion";
                    return false;
                }
                tr.rotation.Normalize();
            }
            if (!IsFiniteTransform(tr)) {
                err = "localOffset contains non-finite values";
                return false;
            }
            out = tr;
            return true;
        }

        bool IsNonIdentityTransform(const Transform &tr) noexcept
        {
            const Transform id = Transform::GetIdentity();
            return std::abs(tr.translation.x - id.translation.x) > 1e-6f || std::abs(tr.translation.y - id.translation.y) > 1e-6f ||
                   std::abs(tr.translation.z - id.translation.z) > 1e-6f || std::abs(tr.scale.x - id.scale.x) > 1e-6f ||
                   std::abs(tr.scale.y - id.scale.y) > 1e-6f || std::abs(tr.scale.z - id.scale.z) > 1e-6f ||
                   std::abs(tr.rotation.x - id.rotation.x) > 1e-6f || std::abs(tr.rotation.y - id.rotation.y) > 1e-6f ||
                   std::abs(tr.rotation.z - id.rotation.z) > 1e-6f || std::abs(tr.rotation.w - id.rotation.w) > 1e-6f;
        }

        void WriteJsonTransformObj(rapidjson::PrettyWriter<rapidjson::StringBuffer> &w, const Transform &tr)
        {
            w.StartObject();
            w.Key("translation");
            w.StartArray();
            w.Double(tr.translation.x);
            w.Double(tr.translation.y);
            w.Double(tr.translation.z);
            w.EndArray();
            w.Key("rotation");
            w.StartArray();
            w.Double(tr.rotation.x);
            w.Double(tr.rotation.y);
            w.Double(tr.rotation.z);
            w.Double(tr.rotation.w);
            w.EndArray();
            w.Key("scale");
            w.StartArray();
            w.Double(tr.scale.x);
            w.Double(tr.scale.y);
            w.Double(tr.scale.z);
            w.EndArray();
            w.EndObject();
        }
    } // namespace

    void AnimationClipAssetData::clear()
    {
        version           = CURRENT_VERSION;
        name.clear();
        frameRate         = 30.f;
        skeleton          = {};
        sourceFrameCount  = 0;
        encoding          = ClipTrackEncoding::Raw;
        aclSkeletonLayout = 0;
        aclNumBones       = 0;
        aclNumSamples     = 0;
        aclBlob           = {};
        channels.clear();
        curves.clear();
        events.clear();
        notifyStates.clear();
        sourceTracks.clear();
        sourceCurves.clear();
        sourceEvents.clear();
        sourceNotifyStates.clear();
        sourceAclBlob.clear();
        aclHint    = {};
        validation = AnimationStatus::Error(AnimationError::InvalidAsset, "AnimationClipAssetData is not loaded");
    }

    void AnimationClipAssetData::Save(BinaryOutputArchive &ar) const
    {
        ar.SaveValue(CURRENT_VERSION);
        ar.SaveValue(name);
        ar.SaveValue(frameRate);
        ar.SaveValue(skeleton.ToString());
        ar.SaveValue(sourceFrameCount);
        ar.SaveValue(static_cast<uint8_t>(encoding));
        ar.SaveValue(aclSkeletonLayout);
        ar.SaveValue(aclNumBones);
        ar.SaveValue(aclNumSamples);
        ar.SaveValue(aclBlob.offset);
        ar.SaveValue(aclBlob.size);

        ar.SaveValue(static_cast<uint32_t>(channels.size()));
        for (const auto &ch : channels) {
            ar.SaveValue(ch.name);
            ar.SaveValue(static_cast<uint8_t>(ch.posInterp));
            ar.SaveValue(static_cast<uint8_t>(ch.scaleInterp));
            ar.SaveValue(static_cast<uint8_t>(ch.rotInterp));
            ar.SaveValue(ch.posTimes.offset);
            ar.SaveValue(ch.posTimes.size);
            ar.SaveValue(ch.posValues.offset);
            ar.SaveValue(ch.posValues.size);
            ar.SaveValue(ch.scaleTimes.offset);
            ar.SaveValue(ch.scaleTimes.size);
            ar.SaveValue(ch.scaleValues.offset);
            ar.SaveValue(ch.scaleValues.size);
            ar.SaveValue(ch.rotTimes.offset);
            ar.SaveValue(ch.rotTimes.size);
            ar.SaveValue(ch.rotValues.offset);
            ar.SaveValue(ch.rotValues.size);
        }

        ar.SaveValue(static_cast<uint32_t>(curves.size()));
        for (const auto &c : curves) {
            ar.SaveValue(c.name);
            ar.SaveValue(static_cast<uint8_t>(c.interp));
            ar.SaveValue(c.times.offset);
            ar.SaveValue(c.times.size);
            ar.SaveValue(c.values.offset);
            ar.SaveValue(c.values.size);
        }

        ar.SaveValue(static_cast<uint32_t>(events.size()));
        for (const auto &e : events) {
            ar.SaveValue(e.time);
            ar.SaveValue(e.name);
            ar.SaveValue(e.payloadJson);
            ar.SaveValue(static_cast<uint8_t>(e.targetKind));
            ar.SaveValue(e.targetName);
            SaveTransformBin(ar, e.localOffset);
            ar.SaveValue(e.minWeight);
        }

        ar.SaveValue(static_cast<uint32_t>(notifyStates.size()));
        for (const auto &st : notifyStates) {
            ar.SaveValue(st.startTime);
            ar.SaveValue(st.endTime);
            ar.SaveValue(st.name);
            ar.SaveValue(st.payloadJson);
            ar.SaveValue(static_cast<uint8_t>(st.targetKind));
            ar.SaveValue(st.targetName);
            SaveTransformBin(ar, st.localOffset);
            ar.SaveValue(static_cast<uint8_t>(st.followTarget ? 1u : 0u));
            ar.SaveValue(st.minWeight);
        }
    }

    bool AnimationClipAssetData::ValidateBulk(uint64_t totalBulkSize) const
    {
        const auto checkSlice = [totalBulkSize](const AnimBulkSlice &slice) {
            return BulkSliceFits(slice.offset, slice.size, totalBulkSize);
        };
        if (encoding == ClipTrackEncoding::Acl && aclNumBones > 0 && aclBlob.size == 0) {
            return false;
        }
        if (!checkSlice(aclBlob)) {
            return false;
        }
        for (const auto &ch : channels) {
            if (!checkSlice(ch.posTimes) || !checkSlice(ch.posValues) || !checkSlice(ch.scaleTimes) || !checkSlice(ch.scaleValues) ||
                !checkSlice(ch.rotTimes) || !checkSlice(ch.rotValues)) {
                return false;
            }
        }
        for (const auto &c : curves) {
            if (!checkSlice(c.times) || !checkSlice(c.values)) {
                return false;
            }
        }
        return true;
    }

    AnimationStatus AnimationClipAssetData::Load(BinaryInputArchive &ar)
    {
        AnimationClipAssetData candidate;
        const auto             fail = [&](AnimationError err, const char *msg) -> AnimationStatus {
            ar.Invalidate();
            return AnimationStatus::Error(err, msg);
        };
        ar.LoadValue(candidate.version);
        if (!ar.IsValid() || candidate.version != CURRENT_VERSION) {
            return fail(AnimationError::UnsupportedVersion, "unsupported AnimationClip product version; recook source");
        }
        if (!LoadCheckedString(ar, candidate.name, 4096u, true)) {
            return fail(AnimationError::InvalidAsset, "invalid clip name");
        }
        ar.LoadValue(candidate.frameRate);
        std::string skelStr;
        if (!LoadCheckedString(ar, skelStr, 64u, true)) {
            return fail(AnimationError::InvalidAsset, "invalid clip skeleton UUID string");
        }
        if (!ParseOptionalUuidString(skelStr, candidate.skeleton)) {
            return fail(AnimationError::InvalidAsset, "invalid clip skeleton UUID format");
        }
        ar.LoadValue(candidate.sourceFrameCount);

        uint8_t encRaw = 0;
        ar.LoadValue(encRaw);
        if (!ar.IsValid() || !IsValidClipTrackEncoding(encRaw)) {
            return fail(AnimationError::InvalidAsset, "invalid clip track encoding");
        }
        candidate.encoding = static_cast<ClipTrackEncoding>(encRaw);
        ar.LoadValue(candidate.aclSkeletonLayout);
        ar.LoadValue(candidate.aclNumBones);
        ar.LoadValue(candidate.aclNumSamples);
        ar.LoadValue(candidate.aclBlob.offset);
        ar.LoadValue(candidate.aclBlob.size);

        if (!std::isfinite(candidate.frameRate) || candidate.frameRate <= 0.f) {
            return fail(AnimationError::InvalidDuration, "clip frameRate invalid");
        }

        uint32_t chCount = 0;
        ar.LoadValue(chCount);
        if (!ar.IsValid() || chCount > ANIM_MAX_BONE) {
            return fail(AnimationError::InvalidChannel, "clip channel count exceeds 256");
        }
        candidate.channels.resize(chCount);
        for (auto &ch : candidate.channels) {
            if (!LoadCheckedString(ar, ch.name, 4096u, false)) {
                return fail(AnimationError::InvalidChannel, "invalid channel bone name");
            }
            uint8_t pi = 0, si = 0, ri = 0;
            ar.LoadValue(pi);
            ar.LoadValue(si);
            ar.LoadValue(ri);
            if (!ar.IsValid() || !IsValidAnimInterpolation(pi) || !IsValidAnimInterpolation(si) || !IsValidAnimInterpolation(ri)) {
                return fail(AnimationError::InvalidChannel, "invalid channel interpolation enum");
            }
            ch.posInterp   = static_cast<AnimInterpolation>(pi);
            ch.scaleInterp = static_cast<AnimInterpolation>(si);
            ch.rotInterp   = static_cast<AnimInterpolation>(ri);
            ar.LoadValue(ch.posTimes.offset);
            ar.LoadValue(ch.posTimes.size);
            ar.LoadValue(ch.posValues.offset);
            ar.LoadValue(ch.posValues.size);
            ar.LoadValue(ch.scaleTimes.offset);
            ar.LoadValue(ch.scaleTimes.size);
            ar.LoadValue(ch.scaleValues.offset);
            ar.LoadValue(ch.scaleValues.size);
            ar.LoadValue(ch.rotTimes.offset);
            ar.LoadValue(ch.rotTimes.size);
            ar.LoadValue(ch.rotValues.offset);
            ar.LoadValue(ch.rotValues.size);
        }

        uint32_t curveCount = 0;
        ar.LoadValue(curveCount);
        if (!ar.IsValid() || curveCount > 512u) {
            return fail(AnimationError::InvalidChannel, "invalid curve count");
        }
        candidate.curves.resize(curveCount);
        for (auto &c : candidate.curves) {
            uint8_t ci = 0;
            if (!LoadCheckedString(ar, c.name, 4096u, false)) {
                return fail(AnimationError::InvalidChannel, "invalid curve name");
            }
            ar.LoadValue(ci);
            if (!ar.IsValid() || !IsValidAnimInterpolation(ci)) {
                return fail(AnimationError::InvalidChannel, "invalid curve interpolation");
            }
            c.interp = static_cast<AnimInterpolation>(ci);
            ar.LoadValue(c.times.offset);
            ar.LoadValue(c.times.size);
            ar.LoadValue(c.values.offset);
            ar.LoadValue(c.values.size);
        }

        uint32_t evCount = 0;
        ar.LoadValue(evCount);
        if (!ar.IsValid() || evCount > 4096u) {
            return fail(AnimationError::InvalidChannel, "invalid event count");
        }
        candidate.events.resize(evCount);
        for (auto &e : candidate.events) {
            ar.LoadValue(e.time);
            uint8_t tkRaw = 0;
            if (!LoadCheckedString(ar, e.name, 4096u, false) || !LoadCheckedString(ar, e.payloadJson, 65536u, true)) {
                return fail(AnimationError::InvalidChannel, "invalid event entry");
            }
            ar.LoadValue(tkRaw);
            if (!ar.IsValid() || !IsValidAnimNotifyTargetKind(tkRaw)) {
                return fail(AnimationError::InvalidChannel, "invalid event targetKind");
            }
            e.targetKind = static_cast<AnimNotifyTargetKind>(tkRaw);
            if (!LoadCheckedString(ar, e.targetName, 4096u, true) || !LoadTransformBin(ar, e.localOffset)) {
                return fail(AnimationError::InvalidChannel, "invalid event spatial binding");
            }
            ar.LoadValue(e.minWeight);
            if (!ar.IsValid() || !std::isfinite(e.minWeight) || e.minWeight < 0.f) {
                return fail(AnimationError::InvalidChannel, "invalid event minWeight");
            }
        }

        uint32_t nsCount = 0;
        ar.LoadValue(nsCount);
        if (!ar.IsValid() || nsCount > 4096u) {
            return fail(AnimationError::InvalidChannel, "invalid notify state count");
        }
        candidate.notifyStates.resize(nsCount);
        for (auto &st : candidate.notifyStates) {
            ar.LoadValue(st.startTime);
            ar.LoadValue(st.endTime);
            if (!LoadCheckedString(ar, st.name, 4096u, false) || !LoadCheckedString(ar, st.payloadJson, 65536u, true)) {
                return fail(AnimationError::InvalidChannel, "invalid notify state entry");
            }
            uint8_t tkRaw = 0;
            ar.LoadValue(tkRaw);
            if (!ar.IsValid() || !IsValidAnimNotifyTargetKind(tkRaw)) {
                return fail(AnimationError::InvalidChannel, "invalid notify state targetKind");
            }
            st.targetKind = static_cast<AnimNotifyTargetKind>(tkRaw);
            if (!LoadCheckedString(ar, st.targetName, 4096u, true) || !LoadTransformBin(ar, st.localOffset)) {
                return fail(AnimationError::InvalidChannel, "invalid notify state spatial binding");
            }
            uint8_t followRaw = 1;
            ar.LoadValue(followRaw);
            ar.LoadValue(st.minWeight);
            if (!ar.IsValid() || !std::isfinite(st.startTime) || !std::isfinite(st.endTime) || st.startTime < 0.f ||
                st.endTime < st.startTime || !std::isfinite(st.minWeight) || st.minWeight < 0.f) {
                return fail(AnimationError::InvalidChannel, "invalid notify state timing or weight");
            }
            st.followTarget = (followRaw != 0u);
        }

        if (!ar.IsValid()) {
            return fail(AnimationError::InvalidAsset, "truncated AnimationClip binary product");
        }
        candidate.validation = AnimationStatus::Ok();
        *this                = std::move(candidate);
        return AnimationStatus::Ok();
    }

    AnimationStatus AnimationClipAssetData::PopulateFromClip(const AnimationClip &clip, const Uuid &skeletonUuid, const AnimAclBuildHint &hint)
    {
        if (const auto s = clip.Validate(); !s) {
            return s;
        }
        clear();
        name             = std::string(clip.GetName().GetStr());
        frameRate        = clip.GetFrameRate();
        skeleton         = skeletonUuid;
        sourceFrameCount = clip.GetFrameCount();
        sourceTracks       = clip.GetTracks();
        sourceCurves       = clip.GetCurves();
        sourceEvents       = clip.GetEvents();
        sourceNotifyStates = clip.GetNotifyStates();
        aclHint            = hint;
        if (clip.HasCompressedPayload()) {
            encoding            = ClipTrackEncoding::Acl;
            aclSkeletonLayout   = clip.GetCompressedPayload().GetSkeletonLayout();
            aclNumBones         = clip.GetCompressedPayload().GetNumBones();
            aclNumSamples       = clip.GetCompressedPayload().GetNumSamples();
            const auto blobSpan = clip.GetCompressedPayload().GetBlob();
            sourceAclBlob.assign(blobSpan.begin(), blobSpan.end());
        }
        validation = AnimationStatus::Ok();
        return AnimationStatus::Ok();
    }

    AnimationStatus AnimationClipAssetData::BuildBulk(std::vector<uint8_t> &outBulk)
    {
        if (!std::isfinite(frameRate) || frameRate <= 0.f) {
            return AnimationStatus::Error(AnimationError::InvalidDuration, "clip frameRate invalid");
        }

        std::vector<uint8_t>           tmpBulk;
        std::vector<AnimChannelHeader> tmpChannels;
        std::vector<AnimCurveHeader>   tmpCurves;
        std::vector<AnimEventHeader>       tmpEvents;
        std::vector<AnimNotifyStateHeader> tmpNotifyStates;
        AnimBulkSlice                      tmpAclBlob{};

        if (!sourceAclBlob.empty() && encoding == ClipTrackEncoding::Acl) {
            if (!AppendBytes(tmpBulk, sourceAclBlob.data(), sourceAclBlob.size(), tmpAclBlob)) {
                return AnimationStatus::Error(AnimationError::InvalidAsset, "clip ACL bulk exceeds 4 GiB limit");
            }
        }

        tmpChannels.reserve(sourceTracks.size());
        for (const auto &t : sourceTracks) {
            if (const auto s = t.Validate(); !s) {
                return s;
            }
            AnimChannelHeader ch;
            ch.name        = std::string(t.boneName.GetStr());
            ch.posInterp   = t.position.interpolation;
            ch.scaleInterp = t.scale.interpolation;
            ch.rotInterp   = t.rotation.interpolation;
            if (!AppendBytes(tmpBulk, t.position.times.data(), t.position.times.size() * sizeof(AnimTimeKey), ch.posTimes) ||
                !AppendBytes(tmpBulk, t.position.values.data(), t.position.values.size() * sizeof(Vector3), ch.posValues) ||
                !AppendBytes(tmpBulk, t.scale.times.data(), t.scale.times.size() * sizeof(AnimTimeKey), ch.scaleTimes) ||
                !AppendBytes(tmpBulk, t.scale.values.data(), t.scale.values.size() * sizeof(Vector3), ch.scaleValues) ||
                !AppendBytes(tmpBulk, t.rotation.times.data(), t.rotation.times.size() * sizeof(AnimTimeKey), ch.rotTimes) ||
                !AppendBytes(tmpBulk, t.rotation.values.data(), t.rotation.values.size() * sizeof(Quaternion), ch.rotValues)) {
                return AnimationStatus::Error(AnimationError::InvalidAsset, "clip track bulk exceeds 4 GiB limit");
            }
            tmpChannels.push_back(std::move(ch));
        }

        tmpCurves.reserve(sourceCurves.size());
        for (const auto &c : sourceCurves) {
            if (const auto s = c.Validate(); !s) {
                return s;
            }
            AnimCurveHeader ch;
            ch.name   = std::string(c.curveName.GetStr());
            ch.interp = c.keys.interpolation;
            if (!AppendBytes(tmpBulk, c.keys.times.data(), c.keys.times.size() * sizeof(AnimTimeKey), ch.times) ||
                !AppendBytes(tmpBulk, c.keys.values.data(), c.keys.values.size() * sizeof(float), ch.values)) {
                return AnimationStatus::Error(AnimationError::InvalidAsset, "clip curve bulk exceeds 4 GiB limit");
            }
            tmpCurves.push_back(std::move(ch));
        }

        tmpEvents.reserve(sourceEvents.size());
        for (const auto &e : sourceEvents) {
            tmpEvents.push_back(AnimEventHeader{e.time, std::string(e.name.GetStr()), e.payloadJson, e.targetKind,
                                                std::string(e.targetName.GetStr()), e.localOffset, e.minWeight});
        }

        tmpNotifyStates.reserve(sourceNotifyStates.size());
        for (const auto &st : sourceNotifyStates) {
            tmpNotifyStates.push_back(AnimNotifyStateHeader{st.startTime, st.endTime, std::string(st.name.GetStr()), st.payloadJson,
                                                            st.targetKind, std::string(st.targetName.GetStr()), st.localOffset,
                                                            st.followTarget, st.minWeight});
        }

        outBulk      = std::move(tmpBulk);
        channels     = std::move(tmpChannels);
        curves       = std::move(tmpCurves);
        events       = std::move(tmpEvents);
        notifyStates = std::move(tmpNotifyStates);
        aclBlob      = tmpAclBlob;
        validation   = AnimationStatus::Ok();
        return AnimationStatus::Ok();
    }

    AnimationStatus ParseAnimJsonSource(std::string_view  jsonText,
                                        AnimationClip    &outClip,
                                        Uuid             &outSkeletonUuid,
                                        AnimAclBuildHint &outAclHint)
    {
        if (jsonText.empty() || jsonText.size() > (16u * 1024u * 1024u)) {
            return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim JSON is empty or exceeds 16 MiB");
        }
        rapidjson::Document doc;
        doc.Parse(jsonText.data(), jsonText.size());
        if (doc.HasParseError() || !doc.IsObject()) {
            return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim source is not valid JSON");
        }

        AnimationClip    parsedClip;
        Uuid             parsedSkelUuid;
        AnimAclBuildHint parsedHint;

        if (doc.HasMember("name")) {
            if (!doc["name"].IsString()) {
                return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim 'name' must be string");
            }
            parsedClip.SetName(Name(doc["name"].GetString()));
        }
        if (doc.HasMember("skeleton")) {
            if (!doc["skeleton"].IsString()) {
                return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim 'skeleton' must be string");
            }
            if (!ParseOptionalUuidString(std::string_view(doc["skeleton"].GetString(), doc["skeleton"].GetStringLength()), parsedSkelUuid)) {
                return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim 'skeleton' UUID is invalid");
            }
        }
        if (doc.HasMember("frameRate")) {
            if (!doc["frameRate"].IsNumber()) {
                return AnimationStatus::Error(AnimationError::InvalidDuration, ".anim 'frameRate' must be number");
            }
            const float fr = static_cast<float>(doc["frameRate"].GetDouble());
            if (!std::isfinite(fr) || fr <= 0.f) {
                return AnimationStatus::Error(AnimationError::InvalidDuration, ".anim 'frameRate' must be finite and positive");
            }
            parsedClip.SetFrameRate(fr);
        }
        if (doc.HasMember("frameCount")) {
            if (!doc["frameCount"].IsUint()) {
                return AnimationStatus::Error(AnimationError::InvalidDuration, ".anim 'frameCount' must be unsigned integer");
            }
            parsedClip.SetSourceFrameCount(doc["frameCount"].GetUint());
        }
        if (doc.HasMember("compression")) {
            if (!doc["compression"].IsObject()) {
                return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim 'compression' must be object");
            }
            const auto &comp = doc["compression"];
            if (comp.HasMember("enabled")) {
                if (!comp["enabled"].IsBool()) {
                    return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim compression.enabled must be bool");
                }
                parsedHint.enabled = comp["enabled"].GetBool();
            }
            if (comp.HasMember("errorThreshold")) {
                if (!comp["errorThreshold"].IsNumber()) {
                    return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim compression.errorThreshold must be number");
                }
                const float errT = static_cast<float>(comp["errorThreshold"].GetDouble());
                if (!std::isfinite(errT) || errT <= 0.f) {
                    return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim compression.errorThreshold must be positive and finite");
                }
                parsedHint.errorThreshold = errT;
            }
            if (comp.HasMember("level")) {
                if (!comp["level"].IsUint() || comp["level"].GetUint() > 4u) {
                    return AnimationStatus::Error(AnimationError::InvalidAsset, ".anim compression.level must be uint in [0, 4]");
                }
                parsedHint.compressionLevel = static_cast<uint8_t>(comp["level"].GetUint());
            }
        }

        if (doc.HasMember("tracks")) {
            if (!doc["tracks"].IsArray()) {
                return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim 'tracks' must be array");
            }
            for (const auto &trVal : doc["tracks"].GetArray()) {
                if (!trVal.IsObject() || !trVal.HasMember("bone") || !trVal["bone"].IsString()) {
                    return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim track requires string 'bone'");
                }
                AnimBoneTrack track;
                track.boneName = Name(trVal["bone"].GetString());

                auto readVec3Track = [&](const char *key, AnimKeyTrack<Vector3> &dst) -> AnimationStatus {
                    if (!trVal.HasMember(key)) {
                        return AnimationStatus::Ok();
                    }
                    const auto &obj = trVal[key];
                    if (!obj.IsObject()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, std::string("track.") + key + " must be object");
                    }
                    if (obj.HasMember("interpolation")) {
                        if (!obj["interpolation"].IsString() || !ParseInterp(obj["interpolation"].GetString(), dst.interpolation)) {
                            return AnimationStatus::Error(AnimationError::InvalidChannel, "invalid interpolation mode");
                        }
                    }
                    if (obj.HasMember("keys")) {
                        if (!obj["keys"].IsArray()) {
                            return AnimationStatus::Error(AnimationError::InvalidChannel, std::string("track.") + key + ".keys must be array");
                        }
                        for (const auto &k : obj["keys"].GetArray()) {
                            if (!k.IsObject() || !k.HasMember("frame") || !k["frame"].IsInt() || !k.HasMember("value") ||
                                !k["value"].IsArray() || k["value"].Size() != 3) {
                                return AnimationStatus::Error(AnimationError::InvalidChannel, "vec3 key requires int frame and 3-number value");
                            }
                            const auto &v = k["value"];
                            if (!v[0].IsNumber() || !v[1].IsNumber() || !v[2].IsNumber()) {
                                return AnimationStatus::Error(AnimationError::InvalidChannel, "vec3 key elements must be numbers");
                            }
                            const Vector3 vec{static_cast<float>(v[0].GetDouble()),
                                              static_cast<float>(v[1].GetDouble()),
                                              static_cast<float>(v[2].GetDouble())};
                            if (!animation::IsFiniteVec3(vec)) {
                                return AnimationStatus::Error(AnimationError::InvalidChannel, "vec3 key contains non-finite values");
                            }
                            dst.times.push_back(k["frame"].GetInt());
                            dst.values.push_back(vec);
                        }
                    }
                    return AnimationStatus::Ok();
                };

                if (const auto s = readVec3Track("position", track.position); !s) {
                    return s;
                }
                if (const auto s = readVec3Track("scale", track.scale); !s) {
                    return s;
                }
                if (trVal.HasMember("rotation")) {
                    const auto &obj = trVal["rotation"];
                    if (!obj.IsObject()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, "track.rotation must be object");
                    }
                    if (obj.HasMember("interpolation")) {
                        if (!obj["interpolation"].IsString() || !ParseInterp(obj["interpolation"].GetString(), track.rotation.interpolation)) {
                            return AnimationStatus::Error(AnimationError::InvalidChannel, "invalid rotation interpolation mode");
                        }
                    }
                    if (obj.HasMember("keys")) {
                        if (!obj["keys"].IsArray()) {
                            return AnimationStatus::Error(AnimationError::InvalidChannel, "track.rotation.keys must be array");
                        }
                        for (const auto &k : obj["keys"].GetArray()) {
                            if (!k.IsObject() || !k.HasMember("frame") || !k["frame"].IsInt() || !k.HasMember("value") ||
                                !k["value"].IsArray() || k["value"].Size() != 4) {
                                return AnimationStatus::Error(AnimationError::InvalidChannel, "rotation key requires int frame and [x,y,z,w]");
                            }
                            const auto &v = k["value"];
                            if (!v[0].IsNumber() || !v[1].IsNumber() || !v[2].IsNumber() || !v[3].IsNumber()) {
                                return AnimationStatus::Error(AnimationError::InvalidChannel, "rotation key elements must be numbers");
                            }
                            Quaternion q(static_cast<float>(v[3].GetDouble()),
                                         static_cast<float>(v[0].GetDouble()),
                                         static_cast<float>(v[1].GetDouble()),
                                         static_cast<float>(v[2].GetDouble()));
                            if (!animation::IsFiniteQuat(q) || q.Dot(q) <= 1e-8f) {
                                return AnimationStatus::Error(AnimationError::InvalidChannel, "rotation key is non-finite or zero-length");
                            }
                            q.Normalize();
                            track.rotation.times.push_back(k["frame"].GetInt());
                            track.rotation.values.push_back(q);
                        }
                    }
                }
                if (const auto s = parsedClip.AddTrack(std::move(track)); !s) {
                    return s;
                }
            }
        }

        if (doc.HasMember("curves")) {
            if (!doc["curves"].IsArray()) {
                return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim 'curves' must be array");
            }
            for (const auto &cVal : doc["curves"].GetArray()) {
                if (!cVal.IsObject() || !cVal.HasMember("name") || !cVal["name"].IsString()) {
                    return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim curve requires string 'name'");
                }
                AnimFloatCurveTrack curve;
                curve.curveName = Name(cVal["name"].GetString());
                if (cVal.HasMember("interpolation")) {
                    if (!cVal["interpolation"].IsString() || !ParseInterp(cVal["interpolation"].GetString(), curve.keys.interpolation)) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, "invalid curve interpolation");
                    }
                }
                if (cVal.HasMember("keys")) {
                    if (!cVal["keys"].IsArray()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim curve.keys must be array");
                    }
                    for (const auto &k : cVal["keys"].GetArray()) {
                        if (!k.IsObject() || !k.HasMember("frame") || !k["frame"].IsInt() || !k.HasMember("value") || !k["value"].IsNumber()) {
                            return AnimationStatus::Error(AnimationError::InvalidChannel, "curve key requires frame and numeric value");
                        }
                        const float fv = static_cast<float>(k["value"].GetDouble());
                        if (!std::isfinite(fv)) {
                            return AnimationStatus::Error(AnimationError::InvalidChannel, "curve key value must be finite");
                        }
                        curve.keys.times.push_back(k["frame"].GetInt());
                        curve.keys.values.push_back(fv);
                    }
                }
                if (const auto s = parsedClip.AddCurve(std::move(curve)); !s) {
                    return s;
                }
            }
        }

        if (doc.HasMember("events")) {
            if (!doc["events"].IsArray()) {
                return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim 'events' must be array");
            }
            for (const auto &eVal : doc["events"].GetArray()) {
                if (!eVal.IsObject() || !eVal.HasMember("name") || !eVal["name"].IsString() || !eVal.HasMember("time") || !eVal["time"].IsNumber()) {
                    return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim event requires 'name' and numeric 'time'");
                }
                AnimEventMarker m;
                m.name = Name(eVal["name"].GetString());
                m.time = static_cast<float>(eVal["time"].GetDouble());
                if (eVal.HasMember("payload")) {
                    if (!eVal["payload"].IsString()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim event payload must be string");
                    }
                    m.payloadJson = eVal["payload"].GetString();
                }
                if (eVal.HasMember("targetKind")) {
                    if (!eVal["targetKind"].IsString() || !ParseAnimNotifyTargetKind(eVal["targetKind"].GetString(), m.targetKind)) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim event targetKind is invalid");
                    }
                }
                if (eVal.HasMember("targetName")) {
                    if (!eVal["targetName"].IsString()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim event targetName must be string");
                    }
                    m.targetName = Name(eVal["targetName"].GetString());
                }
                if (eVal.HasMember("localOffset")) {
                    std::string err;
                    if (!ParseJsonTransformObj(eVal["localOffset"], m.localOffset, err)) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim event " + err);
                    }
                }
                if (eVal.HasMember("minWeight")) {
                    if (!eVal["minWeight"].IsNumber()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim event minWeight must be number");
                    }
                    m.minWeight = static_cast<float>(eVal["minWeight"].GetDouble());
                }
                if (const auto s = parsedClip.AddEvent(std::move(m)); !s) {
                    return s;
                }
            }
        }

        if (doc.HasMember("notifyStates")) {
            if (!doc["notifyStates"].IsArray()) {
                return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim 'notifyStates' must be array");
            }
            for (const auto &nsVal : doc["notifyStates"].GetArray()) {
                if (!nsVal.IsObject() || !nsVal.HasMember("name") || !nsVal["name"].IsString() ||
                    !nsVal.HasMember("startTime") || !nsVal["startTime"].IsNumber() ||
                    !nsVal.HasMember("endTime") || !nsVal["endTime"].IsNumber()) {
                    return AnimationStatus::Error(AnimationError::InvalidChannel,
                                                  ".anim notifyState requires 'name', numeric 'startTime', and numeric 'endTime'");
                }
                AnimNotifyState st;
                st.name      = Name(nsVal["name"].GetString());
                st.startTime = static_cast<float>(nsVal["startTime"].GetDouble());
                st.endTime   = static_cast<float>(nsVal["endTime"].GetDouble());
                if (nsVal.HasMember("payload")) {
                    if (!nsVal["payload"].IsString()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim notifyState payload must be string");
                    }
                    st.payloadJson = nsVal["payload"].GetString();
                }
                if (nsVal.HasMember("targetKind")) {
                    if (!nsVal["targetKind"].IsString() || !ParseAnimNotifyTargetKind(nsVal["targetKind"].GetString(), st.targetKind)) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim notifyState targetKind is invalid");
                    }
                }
                if (nsVal.HasMember("targetName")) {
                    if (!nsVal["targetName"].IsString()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim notifyState targetName must be string");
                    }
                    st.targetName = Name(nsVal["targetName"].GetString());
                }
                if (nsVal.HasMember("localOffset")) {
                    std::string err;
                    if (!ParseJsonTransformObj(nsVal["localOffset"], st.localOffset, err)) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim notifyState " + err);
                    }
                }
                if (nsVal.HasMember("followTarget")) {
                    if (!nsVal["followTarget"].IsBool()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim notifyState followTarget must be bool");
                    }
                    st.followTarget = nsVal["followTarget"].GetBool();
                }
                if (nsVal.HasMember("minWeight")) {
                    if (!nsVal["minWeight"].IsNumber()) {
                        return AnimationStatus::Error(AnimationError::InvalidChannel, ".anim notifyState minWeight must be number");
                    }
                    st.minWeight = static_cast<float>(nsVal["minWeight"].GetDouble());
                }
                if (const auto s = parsedClip.AddNotifyState(std::move(st)); !s) {
                    return s;
                }
            }
        }

        if (const auto s = parsedClip.Validate(); !s) {
            return s;
        }
        outClip.MoveContentsFrom(std::move(parsedClip));
        outSkeletonUuid = parsedSkelUuid;
        outAclHint      = parsedHint;
        return AnimationStatus::Ok();
    }

    AnimationStatus WriteAnimJsonSource(const AnimationClip    &clip,
                                        const Uuid             &skeletonUuid,
                                        const AnimAclBuildHint &aclHint,
                                        std::string            &outJson)
    {
        if (const auto s = clip.Validate(); !s) {
            return s;
        }
        rapidjson::StringBuffer                          buf;
        rapidjson::PrettyWriter<rapidjson::StringBuffer> w(buf);
        w.StartObject();
        w.Key("version");
        w.Uint(AnimationClipAssetData::CURRENT_VERSION);
        w.Key("name");
        w.String(clip.GetName().GetStr().data(), static_cast<rapidjson::SizeType>(clip.GetName().GetStr().size()));
        if (skeletonUuid) {
            w.Key("skeleton");
            w.String(skeletonUuid.ToString().c_str());
        }
        w.Key("frameRate");
        w.Double(clip.GetFrameRate());
        w.Key("frameCount");
        w.Uint(clip.GetFrameCount());

        w.Key("compression");
        w.StartObject();
        w.Key("enabled");
        w.Bool(aclHint.enabled);
        w.Key("errorThreshold");
        w.Double(aclHint.errorThreshold);
        w.Key("level");
        w.Uint(aclHint.compressionLevel);
        w.EndObject();

        w.Key("tracks");
        w.StartArray();
        for (const auto &t : clip.GetTracks()) {
            w.StartObject();
            w.Key("bone");
            w.String(t.boneName.GetStr().data(), static_cast<rapidjson::SizeType>(t.boneName.GetStr().size()));
            auto writeVec3 = [&](const char *key, const AnimKeyTrack<Vector3> &kt) {
                if (kt.Empty()) {
                    return;
                }
                w.Key(key);
                w.StartObject();
                w.Key("interpolation");
                w.String(InterpToStr(kt.interpolation));
                w.Key("keys");
                w.StartArray();
                for (size_t i = 0; i < kt.times.size(); ++i) {
                    w.StartObject();
                    w.Key("frame");
                    w.Int(kt.times[i]);
                    w.Key("value");
                    w.StartArray();
                    w.Double(kt.values[i].x);
                    w.Double(kt.values[i].y);
                    w.Double(kt.values[i].z);
                    w.EndArray();
                    w.EndObject();
                }
                w.EndArray();
                w.EndObject();
            };
            writeVec3("position", t.position);
            writeVec3("scale", t.scale);
            if (!t.rotation.Empty()) {
                w.Key("rotation");
                w.StartObject();
                w.Key("interpolation");
                w.String(InterpToStr(t.rotation.interpolation));
                w.Key("keys");
                w.StartArray();
                for (size_t i = 0; i < t.rotation.times.size(); ++i) {
                    w.StartObject();
                    w.Key("frame");
                    w.Int(t.rotation.times[i]);
                    w.Key("value");
                    w.StartArray();
                    w.Double(t.rotation.values[i].x);
                    w.Double(t.rotation.values[i].y);
                    w.Double(t.rotation.values[i].z);
                    w.Double(t.rotation.values[i].w);
                    w.EndArray();
                    w.EndObject();
                }
                w.EndArray();
                w.EndObject();
            }
            w.EndObject();
        }
        w.EndArray();

        if (!clip.GetCurves().empty()) {
            w.Key("curves");
            w.StartArray();
            for (const auto &c : clip.GetCurves()) {
                w.StartObject();
                w.Key("name");
                w.String(c.curveName.GetStr().data(), static_cast<rapidjson::SizeType>(c.curveName.GetStr().size()));
                w.Key("interpolation");
                w.String(InterpToStr(c.keys.interpolation));
                w.Key("keys");
                w.StartArray();
                for (size_t i = 0; i < c.keys.times.size(); ++i) {
                    w.StartObject();
                    w.Key("frame");
                    w.Int(c.keys.times[i]);
                    w.Key("value");
                    w.Double(c.keys.values[i]);
                    w.EndObject();
                }
                w.EndArray();
                w.EndObject();
            }
            w.EndArray();
        }

        if (!clip.GetEvents().empty()) {
            w.Key("events");
            w.StartArray();
            for (const auto &e : clip.GetEvents()) {
                w.StartObject();
                w.Key("name");
                w.String(e.name.GetStr().data(), static_cast<rapidjson::SizeType>(e.name.GetStr().size()));
                w.Key("time");
                w.Double(e.time);
                if (!e.payloadJson.empty()) {
                    w.Key("payload");
                    w.String(e.payloadJson.c_str());
                }
                if (e.targetKind != AnimNotifyTargetKind::ActorRoot) {
                    w.Key("targetKind");
                    w.String(AnimNotifyTargetKindToString(e.targetKind));
                }
                if (!e.targetName.GetStr().empty()) {
                    w.Key("targetName");
                    w.String(e.targetName.GetStr().data(), static_cast<rapidjson::SizeType>(e.targetName.GetStr().size()));
                }
                if (IsNonIdentityTransform(e.localOffset)) {
                    w.Key("localOffset");
                    WriteJsonTransformObj(w, e.localOffset);
                }
                if (e.minWeight > 0.f) {
                    w.Key("minWeight");
                    w.Double(e.minWeight);
                }
                w.EndObject();
            }
            w.EndArray();
        }
        if (!clip.GetNotifyStates().empty()) {
            w.Key("notifyStates");
            w.StartArray();
            for (const auto &st : clip.GetNotifyStates()) {
                w.StartObject();
                w.Key("name");
                w.String(st.name.GetStr().data(), static_cast<rapidjson::SizeType>(st.name.GetStr().size()));
                w.Key("startTime");
                w.Double(st.startTime);
                w.Key("endTime");
                w.Double(st.endTime);
                if (!st.payloadJson.empty()) {
                    w.Key("payload");
                    w.String(st.payloadJson.c_str());
                }
                if (st.targetKind != AnimNotifyTargetKind::ActorRoot) {
                    w.Key("targetKind");
                    w.String(AnimNotifyTargetKindToString(st.targetKind));
                }
                if (!st.targetName.GetStr().empty()) {
                    w.Key("targetName");
                    w.String(st.targetName.GetStr().data(), static_cast<rapidjson::SizeType>(st.targetName.GetStr().size()));
                }
                if (IsNonIdentityTransform(st.localOffset)) {
                    w.Key("localOffset");
                    WriteJsonTransformObj(w, st.localOffset);
                }
                if (!st.followTarget) {
                    w.Key("followTarget");
                    w.Bool(false);
                }
                if (st.minWeight > 0.f) {
                    w.Key("minWeight");
                    w.Double(st.minWeight);
                }
                w.EndObject();
            }
            w.EndArray();
        }
        w.EndObject();
        outJson.assign(buf.GetString(), buf.GetSize());
        return AnimationStatus::Ok();
    }

    AnimClipPtr FetchOrCreateAnimationClipByAsset(const std::shared_ptr<Asset<AnimationClip>> &asset, AnimationStatus *status)
    {
        auto fail = [&](AnimationStatus err) -> AnimClipPtr {
            if (status != nullptr) {
                *status = std::move(err);
            }
            return {};
        };
        if (asset == nullptr) {
            return fail(AnimationStatus::Error(AnimationError::InvalidAsset, "clip asset is missing"));
        }
        const auto &data = asset->Data();
        if (data.version != AnimationClipAssetData::CURRENT_VERSION) {
            return fail(AnimationStatus::Error(AnimationError::UnsupportedVersion, "unsupported AnimationClip product version; recook source"));
        }
        if (!data.IsLoadValid()) {
            return fail(data.validation);
        }

        AnimationStatus buildStatus;
        const auto clip = asset->GetOrCreateResource([&asset, &buildStatus](Asset<AnimationClip> &value) -> AnimClipPtr {
            const auto &d = value.Data();
            auto        c = CounterPtr<AnimationClip>(new AnimationClip(Name(d.name.c_str())));
            c->SetFrameRate(d.frameRate);
            c->SetSourceFrameCount(d.sourceFrameCount);

            if (d.encoding == ClipTrackEncoding::Acl) {
                if (d.aclBlob.size == 0 || d.aclNumBones == 0 || d.aclNumBones > ANIM_MAX_BONE) {
                    buildStatus = AnimationStatus::Error(AnimationError::InvalidAsset, "ACL clip product has invalid metadata or empty blob");
                    return {};
                }
                std::vector<uint8_t> blob;
                if (!ReadBulkExact(*asset, d.aclBlob.offset, d.aclBlob.size, blob)) {
                    buildStatus = AnimationStatus::Error(AnimationError::InvalidAsset, "failed to read ACL bulk payload");
                    return {};
                }
                if (!c->GetCompressedPayloadMutable().SetBlob(blob, d.aclNumBones, d.aclNumSamples, d.frameRate, d.aclSkeletonLayout)) {
                    buildStatus = AnimationStatus::Error(AnimationError::InvalidAsset, "ACL clip payload failed integrity validation");
                    return {};
                }
            }

            for (const auto &ch : d.channels) {
                AnimBoneTrack tr;
                tr.boneName               = Name(ch.name.c_str());
                tr.position.interpolation = ch.posInterp;
                tr.scale.interpolation    = ch.scaleInterp;
                tr.rotation.interpolation = ch.rotInterp;
                if (!ReadSliceVec(asset, ch.posTimes, tr.position.times) || !ReadSliceVec(asset, ch.posValues, tr.position.values) ||
                    !ReadSliceVec(asset, ch.scaleTimes, tr.scale.times) || !ReadSliceVec(asset, ch.scaleValues, tr.scale.values) ||
                    !ReadSliceVec(asset, ch.rotTimes, tr.rotation.times) || !ReadSliceVec(asset, ch.rotValues, tr.rotation.values)) {
                    buildStatus = AnimationStatus::Error(AnimationError::InvalidChannel, "failed to read clip channel bulk slices");
                    return {};
                }
                if (const auto s = c->AddTrack(std::move(tr)); !s) {
                    buildStatus = s;
                    return {};
                }
            }

            for (const auto &cv : d.curves) {
                AnimFloatCurveTrack ct;
                ct.curveName          = Name(cv.name.c_str());
                ct.keys.interpolation = cv.interp;
                if (!ReadSliceVec(asset, cv.times, ct.keys.times) || !ReadSliceVec(asset, cv.values, ct.keys.values)) {
                    buildStatus = AnimationStatus::Error(AnimationError::InvalidChannel, "failed to read clip curve bulk slices");
                    return {};
                }
                if (const auto s = c->AddCurve(std::move(ct)); !s) {
                    buildStatus = s;
                    return {};
                }
            }

            for (const auto &ev : d.events) {
                AnimEventMarker m;
                m.time        = ev.time;
                m.name        = Name(ev.name.c_str());
                m.payloadJson = ev.payloadJson;
                m.targetKind  = ev.targetKind;
                m.targetName  = ev.targetName.empty() ? Name{} : Name(ev.targetName.c_str());
                m.localOffset = ev.localOffset;
                m.minWeight   = ev.minWeight;
                if (const auto s = c->AddEvent(std::move(m)); !s) {
                    buildStatus = s;
                    return {};
                }
            }

            for (const auto &ns : d.notifyStates) {
                AnimNotifyState st;
                st.startTime    = ns.startTime;
                st.endTime      = ns.endTime;
                st.name         = Name(ns.name.c_str());
                st.payloadJson  = ns.payloadJson;
                st.targetKind   = ns.targetKind;
                st.targetName   = ns.targetName.empty() ? Name{} : Name(ns.targetName.c_str());
                st.localOffset  = ns.localOffset;
                st.followTarget = ns.followTarget;
                st.minWeight    = ns.minWeight;
                if (const auto s = c->AddNotifyState(std::move(st)); !s) {
                    buildStatus = s;
                    return {};
                }
            }

            buildStatus = c->Validate();
            if (!buildStatus) {
                return AnimClipPtr{};
            }
            value.ReleaseBulk();
            return c;
        });

        if (status != nullptr) {
            *status = clip ? AnimationStatus::Ok() : (buildStatus ? AnimationStatus::Error(AnimationError::InvalidAsset, "failed to materialize clip") : buildStatus);
        }
        return clip;
    }

    AnimationStatus ResolveSkeletonDataSync(const Uuid             &skeletonUuid,
                                            const ProductBundleKey &bundle,
                                            bool                    preferSourceFirst,
                                            SkeletonData           &outData)
    {
        if (!skeletonUuid) {
            return AnimationStatus::Error(AnimationError::InvalidSkeleton, "skeleton UUID is empty");
        }
        auto *manager = AssetManager::Get();
        auto *db      = AssetDataBase::Get();

        const auto trySource = [&](AnimationStatus &parseError) -> bool {
            if (db == nullptr) {
                return false;
            }
            const auto skelSrc = db->FindAsset(skeletonUuid);
            if (!skelSrc || skelSrc->ext != ".skeleton") {
                return false;
            }
            auto skelFile = db->OpenFile(skelSrc);
            if (!skelFile) {
                skelFile = db->OpenFile(skelSrc->path);
            }
            if (!skelFile) {
                return false;
            }
            std::string skelText;
            if (!skelFile->ReadString(skelText)) {
                return false;
            }
            SkeletonData parsed;
            if (const auto s = ParseSkeletonSource(skelText, parsed); !s) {
                parseError = AnimationStatus::Error(s.error, "failed to parse skeleton source: " + s.message);
                return false;
            }
            outData = std::move(parsed);
            return true;
        };

        const auto tryCooked = [&]() -> bool {
            if (manager == nullptr) {
                return false;
            }
            if (const auto cached = manager->FindAsset<Skeleton>(skeletonUuid); cached && cached->IsLoaded()) {
                const auto &data = cached->Data();
                if ((data.version == SkeletonAssetData::CURRENT_VERSION || data.version == SkeletonAssetData::LEGACY_VERSION) &&
                    data.IsLoadValid()) {
                    outData = data;
                    return true;
                }
            }
            AssetProductInspection insp;
            if (manager->InspectProduct(skeletonUuid, bundle, insp) && insp.type == AssetTraits<Skeleton>::ASSET_TYPE && insp.payload) {
                BinaryInputArchive skelBin(*insp.payload);
                SkeletonAssetData  skelData;
                skelData.Load(skelBin);
                if (skelBin.IsValid() && skelData.IsLoadValid()) {
                    outData = std::move(skelData);
                    return true;
                }
            }
            return false;
        };

        AnimationStatus sourceError;
        if (preferSourceFirst) {
            if (trySource(sourceError)) {
                return AnimationStatus::Ok();
            }
            if (!sourceError) {
                return sourceError;
            }
            if (tryCooked()) {
                return AnimationStatus::Ok();
            }
        } else {
            if (tryCooked()) {
                return AnimationStatus::Ok();
            }
            if (trySource(sourceError)) {
                return AnimationStatus::Ok();
            }
            if (!sourceError) {
                return sourceError;
            }
        }
        return AnimationStatus::Error(AnimationError::InvalidSkeleton, "failed to resolve skeleton: " + skeletonUuid.ToString());
    }

} // namespace sky::animation
