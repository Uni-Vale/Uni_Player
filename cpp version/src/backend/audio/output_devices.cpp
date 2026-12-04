#include "audio/output_devices.h"

#include <portaudio.h>

#include <QDebug>
#include <QProcessEnvironment>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <set>
#include <tuple>

namespace uni {

namespace {
std::mutex& paMutex() { static std::mutex m; return m; }
bool g_paInited = false;

bool paInitLocked() {
    if (g_paInited) return true;
    const PaError e = Pa_Initialize();
    if (e != paNoError) {
        qDebug() << "PortAudio initialize failed:" << Pa_GetErrorText(e);
        return false;
    }
    g_paInited = true;
    return true;
}

bool isDigits(const QString& s) {
    if (s.isEmpty()) return false;
    for (QChar c : s) if (!c.isDigit()) return false;
    return true;
}

int nameMatches(const OutputDeviceInfo& device, const DefaultOutput& hint) {
    const QString deviceName = normalizeName(device.name);
    if (deviceName.isEmpty()) return -1;
    int strong = -1, weak = -1;
    for (const QString& raw : {hint.name, hint.identifier}) {
        const QString needle = normalizeName(raw);
        if (needle.isEmpty()) continue;
        if (deviceName == needle) strong = 0;
        else if (deviceName.contains(needle) || needle.contains(deviceName)) { if (weak < 0) weak = 1; }
    }
    return strong >= 0 ? strong : weak;
}
}  // namespace

QString DefaultOutput::key() const {
    const QString value = identifier.isEmpty() ? name : identifier;
    return value.toCaseFolded().simplified();
}

QString OutputDeviceInfo::signature() const {
    return hostapi + QLatin1Char('|') + name + QLatin1Char('|') + QString::number(std::round(defaultSamplerate * 1000.0) / 1000.0, 'f', 3);
}

QString normalizeName(const QString& value) {
    QString out;
    for (QChar ch : value.toCaseFolded())
        if (ch.isLetterOrNumber()) out.append(ch);
    return out;
}

namespace detail {
std::optional<bool>& rankWindowsOverride() { static std::optional<bool> v; return v; }
}

int hostapiRank(const QString& name) {
    const QString lowered = name.toCaseFolded();
#ifdef _WIN32
    bool windows = true;
#else
    bool windows = false;
#endif
    if (detail::rankWindowsOverride()) windows = *detail::rankWindowsOverride();
    static const QStringList win = {"wasapi", "wdm-ks", "directsound", "mme"};
    static const QStringList other = {"pipewire", "pulse", "pipewire-pulse", "alsa", "jack", "oss"};
    const QStringList& order = windows ? win : other;
    for (int i = 0; i < order.size(); ++i)
        if (lowered.contains(order[i])) return i;
    return static_cast<int>(order.size()) + 1;
}

std::optional<OutputDeviceInfo> matchHint(const QList<OutputDeviceInfo>& devices, const std::optional<DefaultOutput>& hint) {
    if (!hint) return std::nullopt;
    std::optional<OutputDeviceInfo> best;
    int bq = 0, br = 0, bi = 0;
    for (const auto& device : devices) {
        const int q = nameMatches(device, *hint);
        if (q < 0) continue;
        const int r = hostapiRank(device.hostapi);
        if (!best || std::tie(q, r, device.index) < std::tie(bq, br, bi)) {
            best = device; bq = q; br = r; bi = device.index;
        }
    }
    return best;
}

void ensurePortAudio() {
    std::lock_guard<std::mutex> l(paMutex());
    paInitLocked();
}

bool refreshPortAudio() {
    std::lock_guard<std::mutex> l(paMutex());
    if (g_paInited) {
        const PaError e = Pa_Terminate();
        if (e != paNoError) qDebug() << "PortAudio terminate failed:" << Pa_GetErrorText(e);
        g_paInited = false;
    }
    return paInitLocked();
}

QList<OutputDeviceInfo> queryOutputDevices() {
    QList<OutputDeviceInfo> result;
    std::lock_guard<std::mutex> l(paMutex());
    if (!paInitLocked()) return result;
    const int count = Pa_GetDeviceCount();
    if (count < 0) return result;
    for (int i = 0; i < count; ++i) {
        const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
        if (!info || info->maxOutputChannels <= 0) continue;
        OutputDeviceInfo d;
        d.index = i;
        d.name = QString::fromUtf8(info->name ? info->name : "");
        if (d.name.isEmpty()) d.name = QStringLiteral("Device %1").arg(i);
        const PaHostApiInfo* api = Pa_GetHostApiInfo(info->hostApi);
        d.hostapi = api && api->name ? QString::fromUtf8(api->name) : QString::number(info->hostApi);
        d.maxOutputChannels = info->maxOutputChannels;
        d.defaultSamplerate = info->defaultSampleRate;
        result.append(d);
    }
    return result;
}

QList<OutputDeviceInfo> selectCandidates(const QList<OutputDeviceInfo>& devices, const std::optional<DefaultOutput>& hint,
                                         std::optional<int> portaudioDefaultIndex, std::optional<QString> overrideValue) {
    if (devices.isEmpty()) return {};
    QString override_ = overrideValue ? *overrideValue : qEnvironmentVariable("UNI_AUDIO_DEVICE");
    override_ = override_.trimmed();
    if (!override_.isEmpty()) {
        QList<OutputDeviceInfo> matches;
        QString digits = override_;
        while (digits.startsWith(QLatin1Char('-'))) digits.remove(0, 1);
        if (isDigits(digits)) {
            const int wanted = override_.toInt();
            for (const auto& d : devices) if (d.index == wanted) matches.append(d);
        } else {
            const QString needle = override_.toCaseFolded();
            for (const auto& d : devices) if (d.name.toCaseFolded().contains(needle)) matches.append(d);
        }
        if (matches.isEmpty()) qWarning() << "UNI_AUDIO_DEVICE=" << override_ << "did not match an output device";
        return matches;
    }

    QList<OutputDeviceInfo> ordered;
    std::set<int> seen;
    auto add = [&](const OutputDeviceInfo& dev, const QString& defaultKey, const QString& endpointId) {
        if (seen.count(dev.index)) return;
        seen.insert(dev.index);
        OutputDeviceInfo copy = dev;
        copy.defaultKey = defaultKey;
        copy.endpointId = endpointId.isEmpty() ? dev.endpointId : endpointId;
        ordered.append(copy);
    };
    if (auto hinted = matchHint(devices, hint)) add(*hinted, hint->key(), hint->identifier);
    if (portaudioDefaultIndex) {
        for (const auto& d : devices)
            if (d.index == *portaudioDefaultIndex) { add(d, hint ? hint->key() : QString(), QString()); break; }
    }
    QList<OutputDeviceInfo> remaining;
    for (const auto& d : devices) if (!seen.count(d.index)) remaining.append(d);
    std::sort(remaining.begin(), remaining.end(), [](const OutputDeviceInfo& a, const OutputDeviceInfo& b) {
        const int ra = hostapiRank(a.hostapi), rb = hostapiRank(b.hostapi);
        if (ra != rb) return ra < rb;
        const QString na = a.name.toCaseFolded(), nb = b.name.toCaseFolded();
        if (na != nb) return na < nb;
        return a.index < b.index;
    });
    for (const auto& d : remaining) add(d, QString(), QString());
    return ordered;
}

QString describeDevices(const QList<OutputDeviceInfo>& devices) {
    QStringList parts;
    for (const auto& d : devices) parts << QStringLiteral("%1:%2 [%3]").arg(d.index).arg(d.name, d.hostapi);
    return parts.join(QStringLiteral(", "));
}

static std::optional<DefaultOutput> portaudioHint() {
    std::lock_guard<std::mutex> l(paMutex());
    if (!paInitLocked()) return std::nullopt;
    const PaDeviceIndex idx = Pa_GetDefaultOutputDevice();
    if (idx == paNoDevice) return std::nullopt;
    const PaDeviceInfo* info = Pa_GetDeviceInfo(idx);
    if (!info) return std::nullopt;
    DefaultOutput o;
    o.name = QString::fromUtf8(info->name ? info->name : "");
    o.source = QStringLiteral("portaudio");
    return o;
}

std::optional<OutputDeviceInfo> findOutputDevice() {
    DefaultOutputMonitor monitor;
    const auto hint = monitor.poll();
    monitor.close();
    int defIndex = -1;
    {
        std::lock_guard<std::mutex> l(paMutex());
        if (paInitLocked()) defIndex = Pa_GetDefaultOutputDevice();
    }
    const auto candidates = selectCandidates(queryOutputDevices(), hint,
                                             defIndex >= 0 ? std::optional<int>(defIndex) : std::nullopt);
    if (candidates.isEmpty()) return std::nullopt;
    return candidates.first();
}

DefaultOutputMonitor::DefaultOutputMonitor() : m_impl(detail::createPlatformMonitor()) {}
DefaultOutputMonitor::~DefaultOutputMonitor() { close(); }

std::optional<DefaultOutput> DefaultOutputMonitor::poll() {
    std::optional<DefaultOutput> hint;
    try {
        if (m_impl) hint = m_impl->poll();
    } catch (...) {
    }
    if (!hint) hint = portaudioHint();
    m_last = hint;
    return hint;
}

void DefaultOutputMonitor::close() { m_impl.reset(); }

}  // namespace uni
