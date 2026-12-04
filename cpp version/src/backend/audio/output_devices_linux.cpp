// Linux default sink discovery through pactl / wpctl (short timeouts).
#include <QElapsedTimer>
#include <QProcess>
#include <QStandardPaths>
#include <QStringList>

#include "audio/output_devices.h"

namespace uni::detail {
namespace {

QString runTool(const QString& program, const QStringList& args, int timeoutMs = 800) {
    QProcess p;
    p.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    p.setStandardErrorFile(QProcess::nullDevice());
    p.start(program, args, QIODevice::ReadOnly);
    if (!p.waitForStarted(timeoutMs)) return {};
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(200);
        return {};
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) return {};
    return QString::fromUtf8(p.readAllStandardOutput());
}

QString pactlSinkDescription(const QString& sink) {
    const QString text = runTool(QStringLiteral("pactl"), {QStringLiteral("list"), QStringLiteral("sinks")}, 1000);
    QString current;
    for (const QString& line : text.split(QLatin1Char('\n'))) {
        const QString s = line.trimmed();
        if (s.startsWith(QLatin1String("Name:"))) current = s.mid(5).trimmed();
        else if (s.startsWith(QLatin1String("Description:")) && current == sink) return s.mid(12).trimmed();
    }
    return {};
}

QString stripQuotes(QString s) {
    s = s.trimmed();
    if (s.size() >= 2 && s.startsWith(QLatin1Char('"')) && s.endsWith(QLatin1Char('"'))) s = s.mid(1, s.size() - 2);
    return s;
}

class LinuxMonitor : public PlatformMonitor {
public:
    std::optional<DefaultOutput> poll() override {
        if (!QStandardPaths::findExecutable(QStringLiteral("pactl")).isEmpty()) {
            const QString sink = runTool(QStringLiteral("pactl"), {QStringLiteral("get-default-sink")}).trimmed();
            if (!sink.isEmpty()) {
                DefaultOutput o;
                const QString desc = pactlSinkDescription(sink);
                o.name = desc.isEmpty() ? sink : desc;
                o.identifier = sink;
                o.source = QStringLiteral("pactl");
                return o;
            }
        }
        if (!QStandardPaths::findExecutable(QStringLiteral("wpctl")).isEmpty()) {
            const QString text = runTool(QStringLiteral("wpctl"), {QStringLiteral("inspect"), QStringLiteral("@DEFAULT_AUDIO_SINK@")}, 1000);
            QString name, id;
            for (const QString& line : text.split(QLatin1Char('\n'))) {
                const QString s = line.trimmed();
                if (s.startsWith(QLatin1String("node.description ="))) name = stripQuotes(s.mid(s.indexOf('=') + 1));
                else if (s.startsWith(QLatin1String("node.name ="))) id = stripQuotes(s.mid(s.indexOf('=') + 1));
            }
            if (!name.isEmpty() || !id.isEmpty()) {
                DefaultOutput o;
                o.name = name.isEmpty() ? id : name;
                o.identifier = id;
                o.source = QStringLiteral("pipewire");
                return o;
            }
        }
        return std::nullopt;
    }
};

}  // namespace

std::unique_ptr<PlatformMonitor> createPlatformMonitor() { return std::make_unique<LinuxMonitor>(); }

}  // namespace uni::detail
