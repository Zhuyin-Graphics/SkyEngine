//
// Created by blues on 2026/3/29.
//

#include <D3D12Instance.h>
#include <D3D12Device.h>
#include <core/logger/Logger.h>
#include <core/platform/Platform.h>

static const char  *TAG  = "AuroraDX12";
static const wchar_t *TAGW = L"AuroraDX12";

namespace sky::aurora {

    enum class VendorID : UINT {
        Unknown = 0,
        INTEL   = 0x8086,
        NVIDIA  = 0x10de,
        AMD     = 0x1002,
    };

    D3D12Instance::~D3D12Instance()
    {
    }

    bool D3D12Instance::Init(const Instance::Descriptor &desc)
    {
        enableDebugLayer = desc.enableDebugLayer;

        if (!CreateFactory(desc)) {
            return false;
        }
        if (!EnumAdapters()) {
            return false;
        }
        return true;
    }

    Device *D3D12Instance::CreateDevice(const DeviceInit &init)
    {
        if (adapters.empty()) {
            LOG_E(TAG, "no adapters available");
            return nullptr;
        }

        auto *device = new D3D12Device(*this);
        if (!device->Init(init)) {
            delete device;
            return nullptr;
        }
        return device;
    }

    bool D3D12Instance::CreateFactory(const Instance::Descriptor &desc)
    {
        (void)desc;
        UINT dxgiFlags           = 0;
        bool factoryDebugEnabled = false;

#if defined(__ID3D12DeviceFactory_INTERFACE_DEFINED__)
        deviceFactory.Reset();
        debugController.Reset();

        static constexpr GUID kClsidDeviceFactory = {0x114863bf, 0xc386, 0x4aee, {0xb3, 0x9d, 0x8f, 0x0b, 0xbb, 0x06, 0x29, 0x55}};
        static constexpr GUID kClsidDebug         = {0xf2352aeb, 0xdd84, 0x49fe, {0xb9, 0x7b, 0xa9, 0xdc, 0xfd, 0xcc, 0x1b, 0x4f}};
        using PfnD3D12GetInterface                = HRESULT(WINAPI *)(REFCLSID, REFIID, void **);

        if (const HMODULE d3d12Mod = GetModuleHandleW(L"d3d12.dll")) {
            if (const auto getInterface = reinterpret_cast<PfnD3D12GetInterface>(GetProcAddress(d3d12Mod, "D3D12GetInterface"))) {
                if (SUCCEEDED(getInterface(kClsidDeviceFactory, IID_PPV_ARGS(&deviceFactory))) && deviceFactory) {
                    // Isolate SkyEngine DX12 devices from process-wide adapter singletons and debug state.
                    (void)deviceFactory->SetFlags(D3D12_DEVICE_FACTORY_FLAG_DISALLOW_STORING_NEW_DEVICE_AS_SINGLETON);
                    if (enableDebugLayer) {
                        if (SUCCEEDED(deviceFactory->GetConfigurationInterface(kClsidDebug, IID_PPV_ARGS(&debugController))) && debugController) {
                            debugController->EnableDebugLayer();
                            dxgiFlags |= DXGI_CREATE_FACTORY_DEBUG;
                            factoryDebugEnabled = true;
                            LOG_I(TAG, "factory-scoped D3D12 debug layer enabled");
                        } else {
                            debugController.Reset();
                            deviceFactory.Reset();
                        }
                    }
                } else {
                    deviceFactory.Reset();
                }
            }
        }
#endif

        if (enableDebugLayer && !factoryDebugEnabled) {
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)))) {
                debugController->EnableDebugLayer();
                dxgiFlags |= DXGI_CREATE_FACTORY_DEBUG;
                LOG_I(TAG, "D3D12 debug layer enabled");
            } else {
                LOG_W(TAG, "failed to enable D3D12 debug layer");
            }
        }

        HRESULT hr = CreateDXGIFactory2(dxgiFlags, IID_PPV_ARGS(&dxgiFactory));
        if (FAILED(hr)) {
            LOG_E(TAG, "failed to create DXGIFactory, HRESULT: 0x%08x", hr);
            return false;
        }
        LOG_I(TAG, "DXGIFactory created");
        return true;
    }

    bool D3D12Instance::EnumAdapters()
    {
        IDXGIAdapter1 *dxgiAdapter = nullptr;
        for (UINT i = 0; dxgiFactory->EnumAdapters1(i, &dxgiAdapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            ComPtr<IDXGIAdapter1> wrapped;
            wrapped.Attach(dxgiAdapter);
            dxgiAdapter = nullptr;

            DXGI_ADAPTER_DESC1 desc = {};
            wrapped->GetDesc1(&desc);

            // skip software adapters
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
                continue;
            }

            LOGW_I(TAGW, L"found adapter: %ls (vendor: 0x%x)", desc.Description, desc.VendorId);

            // prefer discrete GPU (NVIDIA / AMD first)
            if (desc.VendorId == static_cast<UINT>(VendorID::AMD) ||
                desc.VendorId == static_cast<UINT>(VendorID::NVIDIA)) {
                adapters.insert(adapters.begin(), std::move(wrapped));
            } else {
                adapters.push_back(std::move(wrapped));
            }
        }

        if (adapters.empty()) {
            LOG_E(TAG, "no D3D12-capable adapter found");
            return false;
        }
        return true;
    }

} // namespace sky::aurora

extern "C" SKY_EXPORT sky::aurora::Instance::Impl *CreateInstance()
{
    return new sky::aurora::D3D12Instance();
}
