//
// Created on 2026/12/13.
//

#include <weather/editor/WeatherEditor.h>

#include <editor/core/document/EditorWorldContext.h>
#include <editor/ui/UiTheme.h>
#include <framework/asset/AssetManager.h>
#include <framework/interface/Interface.h>
#include <framework/serialization/SerializationContext.h>
#include <weather/IWeatherSession.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <variant>
#include <vector>

namespace sky::weather::editor {
    namespace {
        std::shared_ptr<IWeatherSession> ResolveActiveSession(Uuid &outWorldId, std::string &outStatus)
        {
            outWorldId   = {};
            World *world = sky::editor::EditorWorldContext::Get()->GetWorld();
            if (!world) {
                outStatus = "No active World";
                return nullptr;
            }
            outWorldId     = world->GetRuntimeId();
            auto *provider = Interface<IWeatherWorldProvider>::Get()->GetApi();
            if (!provider) {
                outStatus = "Weather.World module is not active";
                return nullptr;
            }
            auto resolved = provider->Resolve(outWorldId);
            if (const auto *error = std::get_if<WeatherError>(&resolved)) {
                outStatus = error->message;
                return nullptr;
            }
            auto session = std::get<std::shared_ptr<IWeatherSession>>(resolved);
            if (!session) {
                outStatus = "Weather session unavailable";
                return nullptr;
            }
            outStatus = "Connected to live WeatherSession";
            return session;
        }

        float SanitizeFloat(float value, float fallback, float lo, float hi)
        {
            if (!std::isfinite(value))
                value = std::isfinite(fallback) ? fallback : lo;
            return std::clamp(value, lo, hi);
        }

        double SanitizeDouble(double value, double fallback, double lo, double hi)
        {
            if (!std::isfinite(value))
                value = std::isfinite(fallback) ? fallback : lo;
            return std::clamp(value, lo, hi);
        }

        bool SameControls(const WeatherPreviewControls &a, const WeatherPreviewControls &b)
        {
            return a.timeOfDayHours == b.timeOfDayHours && a.timeScale == b.timeScale && a.paused == b.paused &&
                   a.presetAsset == b.presetAsset && a.transitionSeconds == b.transitionSeconds &&
                   a.previewLayerEnabled == b.previewLayerEnabled && a.previewLayerWeight == b.previewLayerWeight &&
                   a.activeLayers == b.activeLayers && a.activeVolumes == b.activeVolumes &&
                   a.sampledCloud == b.sampledCloud && a.sampledRain == b.sampledRain && a.sampledSnow == b.sampledSnow &&
                   a.status == b.status;
        }

        void ClearPreviewLayerOnSession(IWeatherSession &session)
        {
            const auto snapshot = session.AcquireSnapshot();
            if (!snapshot || snapshot->stopped)
                return;
            WeatherCommand clearCmd;
            clearCmd.type    = WeatherCommandType::CLEAR_LAYER;
            clearCmd.layerId = WeatherPreviewPanelProvider::LAYER_ID;
            clearCmd.value   = 0.0;
            const auto res   = session.Enqueue(clearCmd);
            if (const auto *id = std::get_if<uint64_t>(&res)) {
                (void)session.ApplyPendingControls();
                (void)session.ConsumeCompletion(*id);
            }
        }
    } // namespace

    WeatherPreviewPanelProvider::~WeatherPreviewPanelProvider()
    {
        if (lastApplied.previewLayerEnabled) {
            if (auto prev = boundSession.lock())
                ClearPreviewLayerOnSession(*prev);
        }
    }

    std::string WeatherPreviewPanelProvider::GetId() const
    {
        return PANEL_ID;
    }

    std::string WeatherPreviewPanelProvider::GetTitle() const
    {
        return "Weather Preview";
    }

    std::string WeatherPreviewPanelProvider::GetMenuActionId() const
    {
        return MENU_ACTION_ID;
    }

    int WeatherPreviewPanelProvider::GetMenuOrder() const
    {
        return 35;
    }

    sky::editor::CommandService *WeatherPreviewPanelProvider::GetCommands()
    {
        return &panelCommands;
    }

    std::unique_ptr<sky::ui::UIElement> WeatherPreviewPanelProvider::CreateView(sky::ui::UITextSystem *text)
    {
        formSlot.Detach();
        hasRenderedControls = false;
        RefreshTelemetry(true);
        lastCommandRevision = panelCommands.GetRevision();
        const auto &metrics = sky::editor::GetDefaultUiTheme().metrics;
        const sky::ui::UISize fallbackSize{metrics.popupMinWidth + metrics.buttonMinWidth + metrics.controlPad * 2.f, metrics.rowHeight * 10.f};
        auto view           = formSlot.CreateView(text, "Weather Preview", panelCommands,
                                                  {&controls, sky::GetTypeNode(TypeInfo<WeatherPreviewControls>::RegisteredId())},
                                                  [this] { (void)ApplyEditsFromForm(false); }, fallbackSize);
        lastRenderedControls = controls;
        hasRenderedControls  = true;
        return view;
    }

    void WeatherPreviewPanelProvider::Tick(float)
    {
        if (formSlot.HasActiveInteraction())
            return;

        if (awaitingPresetApply) {
            const bool reqReady = !pendingPresetLoad || pendingPresetLoad->IsResolved();
            const bool assetReady =
                !cachedPresetAsset || cachedPresetAsset->GetStatus() != AssetBase::Status::LOADING;
            if (reqReady && assetReady)
                (void)ApplyEditsFromForm(false);
        }

        if (panelCommands.GetRevision() != lastCommandRevision) {
            (void)ApplyEditsFromForm(false);
            return;
        }

        RefreshTelemetry(false);
    }

    bool WeatherPreviewPanelProvider::ApplyControlEdits(const WeatherPreviewControls &next)
    {
        controls = next;
        return ApplyEditsFromForm(true);
    }

    void WeatherPreviewPanelProvider::ClearActivePreviewLayer(bool refreshUi)
    {
        Uuid        worldId;
        std::string status;
        auto        session = ResolveActiveSession(worldId, status);
        auto        prev    = boundSession.lock();
        if (prev)
            ClearPreviewLayerOnSession(*prev);
        if (session && session != prev)
            ClearPreviewLayerOnSession(*session);
        awaitingPresetApply             = false;
        pendingPresetLoad.reset();
        pendingPresetId                 = {};
        stickyError.clear();
        controls.previewLayerEnabled    = false;
        lastApplied.previewLayerEnabled = false;
        if (refreshUi)
            RefreshTelemetry(false);
    }

    void WeatherPreviewPanelProvider::ResetBoundWorld(const Uuid &worldId, const std::shared_ptr<IWeatherSession> &session, bool resetControls)
    {
        if (lastApplied.previewLayerEnabled) {
            if (auto prev = boundSession.lock(); prev && prev != session)
                ClearPreviewLayerOnSession(*prev);
        }
        panelCommands.Clear();
        lastCommandRevision             = panelCommands.GetRevision();
        boundWorld                      = worldId;
        boundSession                    = session;
        hasSyncedWorld                  = true;
        awaitingPresetApply             = false;
        pendingPresetLoad.reset();
        pendingPresetId                 = {};
        lastApplied.previewLayerEnabled = false;
        if (resetControls) {
            stickyError.clear();
            controls.previewLayerEnabled = false;
            controls.timeScale           = 1.0;
            lastApplied.timeScale        = 1.0;
        }
    }

    void WeatherPreviewPanelProvider::RefreshFormIfChanged()
    {
        if (!hasRenderedControls || !SameControls(controls, lastRenderedControls)) {
            lastRenderedControls = controls;
            hasRenderedControls  = true;
            formSlot.Refresh();
        }
    }

    bool WeatherPreviewPanelProvider::ResolvePreviewPreset(const Uuid &id,
                                                           bool        allowBlocking,
                                                           WeatherState &outState,
                                                           bool       &outPending,
                                                           std::string &outError)
    {
        outPending = false;
        if (!id) {
            outError = "Select a cooked WeatherPreset asset to preview";
            return false;
        }
        auto *manager = AssetManager::Get();
        if (!manager) {
            outError = "AssetManager is unavailable";
            return false;
        }
        static const Name presetType(AssetTraits<WeatherPresetAsset>::ASSET_TYPE.data());
        const uint64_t    serial = manager->GetProductChangeSerial();

        if (cachedPresetId != id) {
            cachedPresetAsset.reset();
            cachedPresetId      = id;
            cachedProductSerial = 0;
        } else if (cachedProductSerial != serial) {
            if (cachedPresetAsset && cachedPresetAsset->IsLoaded() && manager->FindAsset(id) == cachedPresetAsset) {
                cachedProductSerial = serial;
            } else {
                cachedPresetAsset.reset();
                cachedProductSerial = 0;
            }
        }

        if (!cachedPresetAsset) {
            if (auto existing = manager->FindAsset(id);
                existing && existing->GetType() == presetType &&
                (existing->IsLoaded() || existing->GetStatus() == AssetBase::Status::LOADING)) {
                cachedPresetAsset   = std::move(existing);
                cachedProductSerial = serial;
            }
        }

        if (!cachedPresetAsset) {
            if (allowBlocking) {
                auto loaded = manager->LoadAsset<WeatherPresetAsset>(id);
                if (!loaded) {
                    outError = "WeatherPreset asset could not be loaded";
                    return false;
                }
                loaded->BlockUntilLoaded();
                cachedPresetAsset   = std::move(loaded);
                cachedProductSerial = serial;
            } else {
                if (!pendingPresetLoad || pendingPresetId != id) {
                    pendingPresetLoad = manager->LoadAssetAsync(id, AssetLoadPolicy::ProductsOnly);
                    pendingPresetId   = id;
                }
                if (!pendingPresetLoad->IsResolved()) {
                    outPending = true;
                    return false;
                }
                AssetPtr raw = pendingPresetLoad->GetAsset();
                pendingPresetLoad.reset();
                pendingPresetId = {};
                if (!raw || raw->GetType() != presetType) {
                    outError = "WeatherPreset asset could not be loaded";
                    return false;
                }
                cachedPresetAsset   = std::move(raw);
                cachedProductSerial = serial;
            }
        }

        if (allowBlocking && cachedPresetAsset->GetStatus() == AssetBase::Status::LOADING)
            cachedPresetAsset->BlockUntilLoaded();

        const auto assetStatus = cachedPresetAsset->GetStatus();
        if (assetStatus == AssetBase::Status::INITIAL || assetStatus == AssetBase::Status::LOADING) {
            outPending = true;
            return false;
        }
        if (assetStatus != AssetBase::Status::LOADED) {
            cachedPresetAsset.reset();
            outError = "WeatherPreset asset product is invalid or incomplete";
            return false;
        }
        const auto &typed = *static_cast<const Asset<WeatherPresetAsset> *>(cachedPresetAsset.get());
        if (!typed.Data().IsLoadValid()) {
            cachedPresetAsset.reset();
            outError = "WeatherPreset asset product is invalid or incomplete";
            return false;
        }
        outState = typed.Data().state;
        outError.clear();
        return true;
    }

    bool WeatherPreviewPanelProvider::ApplyEditsFromForm(bool allowBlocking)
    {
        lastCommandRevision = panelCommands.GetRevision();

        Uuid        worldId;
        std::string status;
        auto        session = ResolveActiveSession(worldId, status);
        if (worldId != boundWorld) {
            ResetBoundWorld(worldId, session, false);
        } else {
            boundSession = session;
        }

        if (!session) {
            stickyError     = status;
            controls.status = status;
            RefreshFormIfChanged();
            return false;
        }
        const auto snapshot = session->AcquireSnapshot();
        if (!snapshot || snapshot->stopped) {
            stickyError     = "Weather session is stopped";
            controls.status = stickyError;
            RefreshFormIfChanged();
            return false;
        }

        const double daySeconds     = snapshot->daySeconds > 0.0 ? snapshot->daySeconds : 86400.0;
        const float  hours          = SanitizeFloat(controls.timeOfDayHours, lastApplied.timeOfDayHours, 0.f, 24.f);
        const double fade           = SanitizeDouble(controls.transitionSeconds, lastApplied.transitionSeconds, 0.0, 60.0);
        const float  weight         = SanitizeFloat(controls.previewLayerWeight, lastApplied.previewLayerWeight, 0.f, 1.f);
        const double scaleValue     = SanitizeDouble(controls.timeScale, lastApplied.timeScale, 0.0, WeatherLimits::MAX_TIME_SCALE);
        controls.timeOfDayHours     = hours;
        controls.transitionSeconds  = fade;
        controls.previewLayerWeight = weight;
        controls.timeScale          = scaleValue;

        struct EnqueuedEdit {
            uint64_t id;
            enum class Kind : uint8_t { Seek, Scale, Pause, LayerEnable, LayerClear } kind;
        };
        std::vector<EnqueuedEdit> sent;
        std::string               lastErr;
        auto                      enqueue = [&](const WeatherCommand &cmd, EnqueuedEdit::Kind kind) {
            const auto res = session->Enqueue(cmd);
            if (const auto *err = std::get_if<WeatherError>(&res)) {
                if (lastErr.empty())
                    lastErr = err->message;
                return false;
            }
            sent.push_back({std::get<uint64_t>(res), kind});
            return true;
        };

        if (std::abs(hours - lastApplied.timeOfDayHours) > 1e-4f) {
            WeatherCommand seek;
            seek.type  = WeatherCommandType::SEEK;
            seek.value = static_cast<double>(snapshot->day) * daySeconds + (static_cast<double>(hours) / 24.0) * daySeconds;
            enqueue(seek, EnqueuedEdit::Kind::Seek);
        }
        if (std::abs(scaleValue - lastApplied.timeScale) > 1e-6) {
            WeatherCommand scale;
            scale.type  = WeatherCommandType::SET_TIME_SCALE;
            scale.value = scaleValue;
            enqueue(scale, EnqueuedEdit::Kind::Scale);
        }
        if (controls.paused != lastApplied.paused) {
            WeatherCommand pauseCmd;
            pauseCmd.type = controls.paused ? WeatherCommandType::PAUSE : WeatherCommandType::RESUME;
            enqueue(pauseCmd, EnqueuedEdit::Kind::Pause);
        }

        bool presetLoading = false;
        const bool layerChanged = controls.previewLayerEnabled != lastApplied.previewLayerEnabled ||
                                  controls.presetAsset != lastApplied.presetAsset ||
                                  std::abs(weight - lastApplied.previewLayerWeight) > 1e-4f;
        if (layerChanged) {
            if (controls.previewLayerEnabled) {
                WeatherState presetState;
                std::string  loadErr;
                if (ResolvePreviewPreset(controls.presetAsset.GetId(), allowBlocking, presetState, presetLoading, loadErr)) {
                    awaitingPresetApply = false;
                    WeatherCommand layerCmd;
                    layerCmd.type     = WeatherCommandType::SET_LAYER;
                    layerCmd.layerId  = LAYER_ID;
                    layerCmd.priority = 1000;
                    layerCmd.weight   = weight;
                    layerCmd.value    = fade;
                    layerCmd.target   = presetState;
                    enqueue(layerCmd, EnqueuedEdit::Kind::LayerEnable);
                } else if (presetLoading) {
                    awaitingPresetApply = true;
                } else {
                    awaitingPresetApply = false;
                    if (lastErr.empty())
                        lastErr = loadErr;
                }
            } else {
                awaitingPresetApply = false;
                pendingPresetLoad.reset();
                pendingPresetId = {};
                if (lastApplied.previewLayerEnabled) {
                    WeatherCommand clearCmd;
                    clearCmd.type    = WeatherCommandType::CLEAR_LAYER;
                    clearCmd.layerId = LAYER_ID;
                    clearCmd.value   = fade;
                    enqueue(clearCmd, EnqueuedEdit::Kind::LayerClear);
                } else {
                    lastApplied.presetAsset        = controls.presetAsset;
                    lastApplied.previewLayerWeight = weight;
                }
            }
        }
        lastApplied.transitionSeconds = fade;

        if (!sent.empty()) {
            const auto applyErr = session->ApplyPendingControls();
            if (applyErr && lastErr.empty())
                lastErr = applyErr->message;
            for (const auto &entry : sent) {
                WeatherCommandOutcome outcome = WeatherCommandOutcome::APPLIED;
                const bool            found   = session->ConsumeCompletion(entry.id, &outcome);
                const bool            applied = found && outcome == WeatherCommandOutcome::APPLIED;
                if (!applied) {
                    if (lastErr.empty())
                        lastErr = "Weather preview command was rejected";
                    continue;
                }
                switch (entry.kind) {
                case EnqueuedEdit::Kind::Seek: lastApplied.timeOfDayHours = hours; break;
                case EnqueuedEdit::Kind::Scale: lastApplied.timeScale = scaleValue; break;
                case EnqueuedEdit::Kind::Pause: lastApplied.paused = controls.paused; break;
                case EnqueuedEdit::Kind::LayerEnable:
                    lastApplied.previewLayerEnabled = true;
                    lastApplied.presetAsset         = controls.presetAsset;
                    lastApplied.previewLayerWeight  = weight;
                    break;
                case EnqueuedEdit::Kind::LayerClear:
                    lastApplied.previewLayerEnabled = false;
                    lastApplied.presetAsset         = controls.presetAsset;
                    lastApplied.previewLayerWeight  = weight;
                    break;
                }
            }
        }

        if (!lastErr.empty())
            stickyError = lastErr;
        else
            stickyError.clear();

        RefreshTelemetry(false);
        if (!lastErr.empty())
            controls.status = lastErr;
        else if (presetLoading)
            controls.status = "Loading WeatherPreset asset...";
        else if (!sent.empty())
            controls.status = "Applied preview controls (non-destructive)";
        RefreshFormIfChanged();
        return lastErr.empty() && !presetLoading;
    }

    void WeatherPreviewPanelProvider::RefreshTelemetry(bool syncControls)
    {
        Uuid        worldId;
        std::string status;
        auto        session      = ResolveActiveSession(worldId, status);
        const bool  worldChanged = worldId != boundWorld || !hasSyncedWorld;
        if (worldChanged) {
            ResetBoundWorld(worldId, session, true);
            syncControls = true;
        } else {
            boundSession = session;
        }

        if (!session) {
            controls.activeLayers  = 0;
            controls.activeVolumes = 0;
            controls.sampledCloud  = 0.f;
            controls.sampledRain   = 0.f;
            controls.sampledSnow   = 0.f;
            controls.status        = status;
            RefreshFormIfChanged();
            return;
        }

        const auto diag        = session->GetDiagnostics();
        const auto snapshot    = session->AcquireSnapshot();
        controls.activeLayers  = diag.activeLayers;
        controls.activeVolumes = diag.activeVolumes;
        if (snapshot) {
            controls.sampledCloud = snapshot->state.cloudCoverage;
            controls.sampledRain  = snapshot->state.rainRate;
            controls.sampledSnow  = snapshot->state.snowRate;
            if (syncControls) {
                const double daySeconds    = snapshot->daySeconds > 0.0 ? snapshot->daySeconds : 86400.0;
                controls.timeOfDayHours    = static_cast<float>((snapshot->secondsWithinDay / daySeconds) * 24.0);
                controls.paused            = snapshot->paused;
                lastApplied.timeOfDayHours = controls.timeOfDayHours;
                lastApplied.paused         = controls.paused;
                if (worldChanged) {
                    lastApplied.timeScale          = controls.timeScale;
                    lastApplied.presetAsset        = controls.presetAsset;
                    lastApplied.transitionSeconds  = controls.transitionSeconds;
                    lastApplied.previewLayerWeight = controls.previewLayerWeight;
                }
            }
        }
        if (!stickyError.empty())
            controls.status = stickyError;
        else if (awaitingPresetApply)
            controls.status = "Loading WeatherPreset asset...";
        else
            controls.status = status;
        RefreshFormIfChanged();
    }

    std::unique_ptr<WeatherPreviewPanelProvider> CreateWeatherPreviewPanelProvider()
    {
        return std::make_unique<WeatherPreviewPanelProvider>();
    }
} // namespace sky::weather::editor
