// Windows default render endpoint through Core Audio (IMMDeviceEnumerator + IPropertyStore friendly name).
#include <windows.h>
#include <initguid.h>
#include <combaseapi.h>
#include <mmdeviceapi.h>
#include <propidl.h>
#include <functiondiscoverykeys_devpkey.h>

#include "audio/output_devices.h"

namespace uni::detail {
namespace {

class WinMonitor : public PlatformMonitor {
public:
    WinMonitor() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        m_comInit = SUCCEEDED(hr);  // S_OK or S_FALSE both need a matching CoUninitialize; RPC_E_CHANGED_MODE does not
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                         reinterpret_cast<void**>(&m_enum));
    }
    ~WinMonitor() override {
        if (m_enum) { m_enum->Release(); m_enum = nullptr; }
        if (m_comInit) CoUninitialize();
    }
    std::optional<DefaultOutput> poll() override {
        if (!m_enum) return std::nullopt;
        IMMDevice* dev = nullptr;
        if (FAILED(m_enum->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || !dev) return std::nullopt;
        QString name, id;
        IPropertyStore* store = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &v))) {
                if (v.vt == VT_LPWSTR && v.pwszVal) name = QString::fromWCharArray(v.pwszVal);
                PropVariantClear(&v);
            }
            store->Release();
        }
        LPWSTR wid = nullptr;
        if (SUCCEEDED(dev->GetId(&wid)) && wid) {
            id = QString::fromWCharArray(wid);
            CoTaskMemFree(wid);
        }
        dev->Release();
        if (name.isEmpty() && id.isEmpty()) return std::nullopt;
        DefaultOutput o;
        o.name = name.isEmpty() ? id : name;
        o.identifier = id;
        o.source = QStringLiteral("windows-coreaudio");
        return o;
    }
private:
    IMMDeviceEnumerator* m_enum = nullptr;
    bool m_comInit = false;
};

}  // namespace

std::unique_ptr<PlatformMonitor> createPlatformMonitor() { return std::make_unique<WinMonitor>(); }

}  // namespace uni::detail
