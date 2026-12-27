#include "common/i18n.h"

#include <QHash>
#include <atomic>

#include "common/i18n_en_table.h"

namespace uni::i18n {

namespace {
std::atomic<int> g_lang{0};  // 0 = ru, 1 = en

const QHash<QString, QString>& table() {
    static const QHash<QString, QString> t = [] {
        QHash<QString, QString> h;
        h.reserve(static_cast<qsizetype>(kEnTableSize));
        for (std::size_t i = 0; i < kEnTableSize; ++i)
            h.insert(QString::fromUtf8(kEnTable[i].ru), QString::fromUtf8(kEnTable[i].en));
        return h;
    }();
    return t;
}

// Subset of str.format(**kwargs): {name}, {{ and }}.  Any error returns `text` unchanged (like the Python code).
QString format(const QString& text, const QVariantMap& args) {
    QString out;
    out.reserve(text.size() + 16);
    const qsizetype n = text.size();
    for (qsizetype i = 0; i < n; ++i) {
        const QChar c = text[i];
        if (c == u'{') {
            if (i + 1 < n && text[i + 1] == u'{') {
                out += u'{';
                ++i;
                continue;
            }
            const qsizetype close = text.indexOf(u'}', i + 1);
            if (close < 0) return text;  // ValueError
            QString field = text.mid(i + 1, close - i - 1);
            const qsizetype colon = field.indexOf(u':');
            if (colon >= 0) field.truncate(colon);
            const qsizetype bang = field.indexOf(u'!');
            if (bang >= 0) field.truncate(bang);
            if (field.isEmpty()) return text;  // IndexError (positional)
            bool isNum = false;
            field.toInt(&isNum);
            if (isNum) return text;  // IndexError
            auto it = args.constFind(field);
            if (it == args.constEnd()) return text;  // KeyError
            out += it->toString();
            i = close;
        } else if (c == u'}') {
            if (i + 1 < n && text[i + 1] == u'}') {
                out += u'}';
                ++i;
                continue;
            }
            return text;  // ValueError: single '}'
        } else {
            out += c;
        }
    }
    return out;
}
}  // namespace

QString normalize(const QString& lang) { return lang == QLatin1String("en") ? QStringLiteral("en") : QStringLiteral("ru"); }

QString setLanguage(const QString& lang) {
    const QString n = normalize(lang);
    g_lang.store(n == QLatin1String("en") ? 1 : 0);
    return n;
}

QString language() { return g_lang.load() == 1 ? QStringLiteral("en") : QStringLiteral("ru"); }

QString tr(const QString& ru, const QVariantMap& args) {
    QString out = ru;
    if (g_lang.load() == 1) {
        auto it = table().constFind(ru);
        if (it != table().constEnd()) out = it.value();
    }
    if (!args.isEmpty()) return format(out, args);
    return out;
}

QVariantMap translations() {
    QVariantMap m;
    for (auto it = table().constBegin(); it != table().constEnd(); ++it) m.insert(it.key(), it.value());
    return m;
}

}  // namespace uni::i18n
