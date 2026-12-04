// Windows shell identity (port of uni_audio/winshell.py): AppUserModelID + Start-menu shortcut.
// The shortcut is made with IShellLinkW + IPropertyStore (no PowerShell), pointing at
// uni_audio_ui.exe next to this (backend) executable.
#include "winshell.h"

#include "common/icons.h"
#include "common/paths.h"

#include <QDebug>
#include <QFile>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <propidl.h>
#include <propsys.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <string>
#include <thread>

namespace uni::winshell {
namespace {

constexpr const wchar_t* kAppUserModelId = L"UniAudio.Player";
constexpr const wchar_t* kShortcutName = L"UNI Audio.lnk";
constexpr const char* kSignatureVersion = "2";

// PKEY_AppUserModel_ID {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 5 (defined locally to avoid
// needing INITGUID / propkey.h link-time symbols).
const PROPERTYKEY kPkeyAppUserModelId = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};

std::wstring envVar(const wchar_t* name) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) return {};
    std::wstring v(n, L'\0');
    n = GetEnvironmentVariableW(name, v.data(), n);
    v.resize(n);
    return v;
}

std::wstring selfExeDir() {
    std::wstring buf(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
    buf.resize(n);
    const size_t slash = buf.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : buf.substr(0, slash);
}

bool fileExists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool readAll(const QString& path, QByteArray& out) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    out = f.readAll();
    return true;
}

bool ensureShortcut() {
    const std::wstring appdata = envVar(L"APPDATA");
    if (appdata.empty()) return false;
    const std::wstring folder = appdata + L"\\Microsoft\\Windows\\Start Menu\\Programs";
    const std::wstring lnk = folder + L"\\" + kShortcutName;

    const QString iconQ = uni::icons::appIconIcoPath();
    const std::wstring icon = iconQ.toStdWString();
    if (icon.empty() || !fileExists(icon)) return false;

    const std::wstring dir = selfExeDir();
    const std::wstring target = dir + L"\\uni_audio_ui.exe";
    if (!fileExists(target)) {
        qWarning() << "Start-menu shortcut skipped: missing" << QString::fromStdWString(target);
        return false;
    }

    // Signature: version | target | args | icon  (same recipe as winshell.py).
    const QString signature = QStringLiteral("%1|%2||%3").arg(QLatin1String(kSignatureVersion),
                                                              QString::fromStdWString(target), iconQ);
    const QString marker = uni::paths::cacheDir() + QStringLiteral("/shortcut.sig");
    QByteArray old;
    if (fileExists(lnk) && readAll(marker, old) && QString::fromUtf8(old) == signature) return true;

    SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);

    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                  reinterpret_cast<void**>(&link));
    if (FAILED(hr) || !link) {
        qWarning() << "Start-menu shortcut: CoCreateInstance(ShellLink) failed" << Qt::hex << quint32(hr);
        return false;
    }
    bool ok = false;
    do {
        link->SetPath(target.c_str());
        link->SetArguments(L"");
        link->SetWorkingDirectory(dir.c_str());
        link->SetIconLocation(icon.c_str(), 0);
        link->SetDescription(L"UNI Audio");

        IPropertyStore* store = nullptr;
        hr = link->QueryInterface(IID_IPropertyStore, reinterpret_cast<void**>(&store));
        if (FAILED(hr) || !store) break;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        const size_t bytes = (wcslen(kAppUserModelId) + 1) * sizeof(wchar_t);
        pv.vt = VT_LPWSTR;
        pv.pwszVal = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
        if (!pv.pwszVal) { store->Release(); break; }
        memcpy(pv.pwszVal, kAppUserModelId, bytes);
        hr = store->SetValue(kPkeyAppUserModelId, pv);
        if (SUCCEEDED(hr)) hr = store->Commit();
        PropVariantClear(&pv);
        store->Release();
        if (FAILED(hr)) break;

        IPersistFile* pf = nullptr;
        hr = link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf));
        if (FAILED(hr) || !pf) break;
        hr = pf->Save(lnk.c_str(), TRUE);
        pf->Release();
        ok = SUCCEEDED(hr);
    } while (false);
    link->Release();

    if (!ok) {
        qWarning() << "Start-menu shortcut was not created, HRESULT" << Qt::hex << quint32(hr);
        return false;
    }
    QFile m(marker);
    if (m.open(QIODevice::WriteOnly | QIODevice::Truncate)) m.write(signature.toUtf8());
    qInfo() << "Start-menu shortcut ready:" << QString::fromStdWString(lnk);
    return true;
}

}  // namespace

void setProcessAppId() {
    const HRESULT hr = SetCurrentProcessExplicitAppUserModelID(kAppUserModelId);
    if (FAILED(hr)) qDebug() << "SetCurrentProcessExplicitAppUserModelID failed" << Qt::hex << quint32(hr);
}

void ensureShortcutAsync() {
    try {
        std::thread([] {
            const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            try {
                ensureShortcut();
            } catch (const std::exception& e) {
                qWarning() << "Start-menu shortcut failed:" << e.what();
            } catch (...) {
                qWarning() << "Start-menu shortcut failed";
            }
            if (SUCCEEDED(init)) CoUninitialize();
        }).detach();
    } catch (const std::exception& e) {
        qWarning() << "Could not start shortcut thread:" << e.what();
    }
}

}  // namespace uni::winshell
