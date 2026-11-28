pragma Singleton
import QtQuick

// Runtime translation.  Source strings are Russian; `dict` maps them to
// English and is supplied by the Python bridge (single table shared with the
// backend).  Reading `lang`/`dict` inside s() makes every binding that calls
// Tr.s("...") re-evaluate when the language changes.
QtObject {
    property string lang: "ru"
    property var dict: ({})

    function s(text) {
        var table = dict;
        if (lang === "en" && table[text] !== undefined)
            return table[text];
        return text;
    }
}
