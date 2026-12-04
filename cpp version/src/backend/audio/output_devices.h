// System default-output discovery and PortAudio device selection (port of output_devices.py).
#pragma once
#include <QList>
#include <QString>
#include <memory>
#include <optional>

namespace uni {

struct DefaultOutput {
    QString name;
    QString identifier;
    QString source;
    QString key() const;   // casefolded, whitespace-collapsed identifier or name
};

struct OutputDeviceInfo {
    int index = 0;
    QString name;
    QString hostapi;
    int maxOutputChannels = 0;
    double defaultSamplerate = 0.0;
    QString endpointId;
    QString defaultKey;
    // hostapi+name+rounded rate (index excluded on purpose, see Python)
    QString signature() const;
};

QString normalizeName(const QString& value);
int hostapiRank(const QString& name);
std::optional<OutputDeviceInfo> matchHint(const QList<OutputDeviceInfo>& devices, const std::optional<DefaultOutput>& hint);
QList<OutputDeviceInfo> queryOutputDevices();
// override: nullopt -> environment UNI_AUDIO_DEVICE
QList<OutputDeviceInfo> selectCandidates(const QList<OutputDeviceInfo>& devices,
                                         const std::optional<DefaultOutput>& hint = std::nullopt,
                                         std::optional<int> portaudioDefaultIndex = std::nullopt,
                                         std::optional<QString> overrideValue = std::nullopt);
bool refreshPortAudio();                 // Pa_Terminate + Pa_Initialize (only safe with no open stream)
void ensurePortAudio();                  // initialise PortAudio once
QString describeDevices(const QList<OutputDeviceInfo>& devices);
std::optional<OutputDeviceInfo> findOutputDevice();

namespace detail {
// Tests only: force Windows (true) / non-Windows (false) host API ranking order.
std::optional<bool>& rankWindowsOverride();
struct PlatformMonitor {
    virtual ~PlatformMonitor() = default;
    virtual std::optional<DefaultOutput> poll() = 0;
};
// Implemented in output_devices_win.cpp / output_devices_linux.cpp (never null).
std::unique_ptr<PlatformMonitor> createPlatformMonitor();
}  // namespace detail

// Polls the REAL system default endpoint (Core Audio on Windows, pactl/wpctl on Linux), falls back to PortAudio's default.
class DefaultOutputMonitor {
public:
    DefaultOutputMonitor();
    ~DefaultOutputMonitor();
    std::optional<DefaultOutput> poll();
    std::optional<DefaultOutput> last() const { return m_last; }
    void close();
private:
    std::unique_ptr<detail::PlatformMonitor> m_impl;
    std::optional<DefaultOutput> m_last;
};

}  // namespace uni
