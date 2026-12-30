#include "filteraliases.h"

#include <QCoreApplication>
#include <QHash>
#include <QSet>
#include <QSettings>

namespace {

// The kind filters, by built-in word.
const QStringList &kinds()
{
    static const QStringList k = {"audio", "zip", "doc", "exe", "folder", "pic", "video"};
    return k;
}

// Every other word the service reads before a colon (src/query.rs). A user word
// may not be one of these, or `case:` could stop meaning "match case".
const QSet<QString> &reserved()
{
    static const QSet<QString> r = {
        "case", "nocase", "regex", "noregex", "path", "nopath", "ww", "wholeword", "wholewords", "noww",
        "nowholeword", "wfn", "wholefilename", "exact", "startwith", "endwith", "file", "files", "folder",
        "folders", "dir", "audio", "video", "pic", "doc", "zip", "exe", "empty", "excluded", "withexcluded",
        "ext", "size", "dm", "datemodified", "parent", "infolder",
    };
    return r;
}

// Words that read a value after the colon (`ext:jpg`): nothing after them is a key.
bool takesValue(const QString &key)
{
    static const QSet<QString> v = {"ext", "size", "dm", "datemodified", "parent", "infolder", "regex"};
    return v.contains(key);
}

QString settingsKey(const QString &canonical)
{
    QString name = canonical;
    if (name.endsWith(QLatin1Char(':')))
        name.chop(1);
    return QStringLiteral("filterAliases/") + name;
}

QString bare(const QString &canonical)
{
    return canonical.endsWith(QLatin1Char(':')) ? canonical.chopped(1) : canonical;
}

// Every user word, lower case, mapped to its built-in word (no colon).
QHash<QString, QString> table()
{
    QHash<QString, QString> t;
    for (const QString &k : kinds())
        for (const QString &w : FilterAliases::aliases(k))
            t.insert(w.toLower(), k);
    return t;
}

} // namespace

QStringList FilterAliases::aliases(const QString &canonical)
{
    return parse(QSettings().value(settingsKey(canonical)).toString());
}

void FilterAliases::setAliases(const QString &canonical, const QStringList &words)
{
    QSettings s;
    if (words.isEmpty())
        s.remove(settingsKey(canonical));
    else
        s.setValue(settingsKey(canonical), words.join(QStringLiteral(", ")));
}

QString FilterAliases::primary(const QString &canonical)
{
    const QStringList a = aliases(canonical);
    return (a.isEmpty() ? bare(canonical) : a.first()) + QLatin1Char(':');
}

QStringList FilterAliases::parse(const QString &text)
{
    QStringList out;
    QString t = text;
    t.replace(QLatin1Char(':'), QLatin1Char(' '));
    t.replace(QLatin1Char(','), QLatin1Char(' '));
    for (const QString &w : t.split(QLatin1Char(' '), Qt::SkipEmptyParts))
        if (!out.contains(w, Qt::CaseInsensitive))
            out << w;
    return out;
}

QString FilterAliases::validate(const QString &canonical, const QStringList &words)
{
    const QString self = bare(canonical);
    const QHash<QString, QString> taken = table();
    for (const QString &w : words) {
        for (const QChar c : w)
            if (!c.isLetterOrNumber())
                return QCoreApplication::translate("FilterAliases", "\"%1\" can only use letters and digits.").arg(w);
        const QString lw = w.toLower();
        if (lw == self)
            continue; // the built-in word, written out: harmless
        if (reserved().contains(lw))
            return QCoreApplication::translate("FilterAliases", "\"%1:\" already means something else in a search.").arg(w);
        const QString owner = taken.value(lw);
        if (!owner.isEmpty() && owner != self)
            return QCoreApplication::translate("FilterAliases", "\"%1:\" is already the shortcut for %2:.").arg(w, owner);
    }
    return QString();
}

QString FilterAliases::expand(const QString &text)
{
    const QHash<QString, QString> t = table();
    if (t.isEmpty())
        return text;
    QString out;
    out.reserve(text.size());
    const int n = text.size();
    int i = 0;
    while (i < n) {
        const QChar c = text[i];
        // Space and the operators the lexer splits on start a new term.
        if (c.isSpace() || c == QLatin1Char('|') || c == QLatin1Char('!') || c == QLatin1Char('<') || c == QLatin1Char('>')) {
            out += c;
            ++i;
            continue;
        }
        // One term: rewrite its leading `key:` words until a quote, a word that
        // takes a value, or text that is not a key.
        bool keys = true;
        bool inQuote = false;
        bool regex = false; // inside `regex:` the operators belong to the pattern
        while (i < n) {
            const QChar d = text[i];
            if (d == QLatin1Char('"')) {
                inQuote = !inQuote;
                keys = false;
                out += d;
                ++i;
                continue;
            }
            if (!inQuote && (d.isSpace() || (!regex && d == QLatin1Char('|'))))
                break;
            if (keys) {
                int j = i;
                while (j < n && text[j].isLetterOrNumber())
                    ++j;
                if (j > i && j < n && text[j] == QLatin1Char(':')) {
                    const QString key = text.mid(i, j - i);
                    const QString lk = key.toLower();
                    const QString canon = t.value(lk);
                    out += canon.isEmpty() ? key : canon;
                    out += QLatin1Char(':');
                    i = j + 1;
                    regex = regex || lk == QLatin1String("regex");
                    if (canon.isEmpty() && (!reserved().contains(lk) || takesValue(lk)))
                        keys = false;
                    continue;
                }
                keys = false;
            }
            out += d;
            ++i;
        }
    }
    return out;
}
