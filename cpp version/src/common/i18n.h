// Russian text is the translation key; English comes from a table (port of i18n.py + i18n_en.py).
#pragma once
#include <QString>
#include <QVariantMap>

namespace uni::i18n {

QString normalize(const QString& lang);          // -> "ru" | "en"
QString setLanguage(const QString& lang);        // returns the normalised language actually set
QString language();                              // current language
// Translate a Russian source string and substitute {name} placeholders from `args`.
QString tr(const QString& ru, const QVariantMap& args = {});
// Whole English table (ru -> en) for the UI; QML's Tr singleton uses it.
QVariantMap translations();

}  // namespace uni::i18n
