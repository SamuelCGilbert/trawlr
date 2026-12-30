#include "filteraliases.h"

#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHash>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSet>
#include <QSettings>
#include <QVBoxLayout>

namespace {

#ifdef Q_OS_MACOS
constexpr bool cfg_mac = true;
#else
constexpr bool cfg_mac = false;
#endif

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

QString bare(const QString &canonical)
{
    return canonical.endsWith(QLatin1Char(':')) ? canonical.chopped(1) : canonical;
}

QString settingsKey(const QString &canonical)
{
    return QStringLiteral("filterAliases/") + bare(canonical);
}

// The service's extension lists (src/query.rs; a Rust test keeps them equal).
const QHash<QString, QString> &builtinExtensions()
{
    static const QHash<QString, QString> e = {
        {"audio", "aac;ac3;aif;aifc;aiff;au;cda;dts;fla;flac;it;m1a;m2a;m3u;m4a;mid;midi;mka;mod;mp2;mp3;mpa;ogg;opus;ra;rmi;spc;snd;umx;voc;wav;wma;xm"},
        {"zip", "7z;ace;arj;bz2;cab;gz;gzip;jar;rar;tar;tgz;z;zip;xz;zst;lz4;tbz2;txz"},
        {"doc", "c;chm;cpp;csv;cxx;doc;docm;docx;dot;dotm;dotx;h;hpp;htm;html;hxx;ini;java;lua;md;mht;mhtml;odp;ods;odt;pdf;potx;potm;ppam;ppsm;ppsx;pps;ppt;pptm;pptx;rtf;sldm;sldx;thmx;txt;vsd;wpd;wps;wri;xlam;xls;xlsb;xlsm;xlsx;xltm;xltx;xml"},
        {"exe", "appimage;bat;bin;cmd;deb;exe;flatpak;msi;msp;rpm;run;scr;sh"},
        {"pic", "ani;avif;bmp;gif;heic;ico;jpe;jpeg;jpg;pcx;png;psd;svg;tga;tif;tiff;webp;wmf"},
        {"video", "3g2;3gp;3gp2;3gpp;amr;amv;asf;avi;bdmv;bik;d2v;divx;drc;dsa;dsm;dss;dsv;evo;f4v;flc;fli;flic;flv;hdmov;ifo;ivf;m1v;m2p;m2t;m2ts;m2v;m4b;m4p;m4v;mkv;mp2v;mp4;mp4v;mpe;mpeg;mpg;mpls;mpv2;mpv4;mov;mts;ogm;ogv;pss;pva;qt;ram;ratdvd;rm;rmm;rmvb;roq;smil;smk;swf;tp;tpr;ts;vob;vp6;webm;wm;wmp;wmv"},
    };
    return e;
}

QString extKey(const QString &canonical)
{
    return QStringLiteral("filterExtensions/") + bare(canonical);
}

// Every user word, lower case, mapped to who owns it: a built-in kind ("video")
// or a custom filter ("@3").
QHash<QString, QString> table()
{
    QHash<QString, QString> t;
    for (const QString &k : kinds())
        for (const QString &w : FilterAliases::aliases(k))
            t.insert(w.toLower(), k);
    for (const FilterAliases::CustomFilter &f : FilterAliases::customFilters())
        for (const QString &w : f.words)
            t.insert(w.toLower(), f.key());
    return t;
}

// How an owner from table() reads in a message.
QString ownerName(const QString &owner)
{
    if (!owner.startsWith(QLatin1Char('@')))
        return owner + QLatin1Char(':');
    for (const FilterAliases::CustomFilter &f : FilterAliases::customFilters())
        if (f.key() == owner)
            return QCoreApplication::translate("FilterAliases", "your %1 filter").arg(f.name);
    return owner;
}

// Why `words` cannot belong to `self` (a kind or "@3"), or an empty string.
QString checkWords(const QString &self, const QStringList &words)
{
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
            return QCoreApplication::translate("FilterAliases", "\"%1:\" is already the shortcut for %2.").arg(w, ownerName(owner));
    }
    return QString();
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
    return checkWords(bare(canonical), words);
}

bool FilterAliases::hasExtensions(const QString &canonical)
{
    // On a Mac `exe:` also finds .app bundles, which an extension list cannot.
    if (cfg_mac && bare(canonical) == QLatin1String("exe"))
        return false;
    return builtinExtensions().contains(bare(canonical));
}

QStringList FilterAliases::defaultExtensions(const QString &canonical)
{
    return builtinExtensions().value(bare(canonical)).split(QLatin1Char(';'), Qt::SkipEmptyParts);
}

QStringList FilterAliases::extensions(const QString &canonical)
{
    if (!hasExtensions(canonical))
        return defaultExtensions(canonical);
    QSettings s;
    if (!s.contains(extKey(canonical)))
        return defaultExtensions(canonical);
    return parseExtensions(s.value(extKey(canonical)).toString());
}

bool FilterAliases::extensionsChanged(const QString &canonical)
{
    return hasExtensions(canonical) && QSettings().contains(extKey(canonical));
}

void FilterAliases::setExtensions(const QString &canonical, const QStringList &exts)
{
    QSettings s;
    if (exts == defaultExtensions(canonical))
        s.remove(extKey(canonical));
    else
        s.setValue(extKey(canonical), exts.join(QLatin1Char(';')));
}

QStringList FilterAliases::parseExtensions(const QString &text)
{
    QStringList out;
    QString t = text.toLower();
    for (QChar sep : {QLatin1Char(';'), QLatin1Char(','), QLatin1Char('\n'), QLatin1Char('\t')})
        t.replace(sep, QLatin1Char(' '));
    for (QString e : t.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
        while (e.startsWith(QLatin1Char('.')) || e.startsWith(QLatin1Char('*')))
            e.remove(0, 1);
        if (!e.isEmpty() && !out.contains(e))
            out << e;
    }
    return out;
}

QString FilterAliases::validateExtensions(const QStringList &exts)
{
    if (exts.isEmpty())
        return QCoreApplication::translate("FilterAliases", "Give at least one extension.");
    for (const QString &e : exts)
        for (const QChar c : e)
            if (!c.isLetterOrNumber() && c != QLatin1Char('_') && c != QLatin1Char('-') && c != QLatin1Char('+'))
                return QCoreApplication::translate("FilterAliases", "\"%1\" is not an extension: use letters and digits, such as mkv.").arg(e);
    return QString();
}

QList<FilterAliases::CustomFilter> FilterAliases::customFilters()
{
    QSettings s;
    QList<CustomFilter> out;
    const int n = s.beginReadArray(QStringLiteral("customFilters"));
    for (int i = 0; i < n; ++i) {
        s.setArrayIndex(i);
        CustomFilter f;
        f.id = s.value(QStringLiteral("id")).toInt();
        f.name = s.value(QStringLiteral("name")).toString();
        f.words = parse(s.value(QStringLiteral("words")).toString());
        f.exts = parseExtensions(s.value(QStringLiteral("extensions")).toString());
        if (f.id > 0 && !f.name.isEmpty() && !f.exts.isEmpty())
            out << f;
    }
    s.endArray();
    return out;
}

static void writeCustomFilters(const QList<FilterAliases::CustomFilter> &list)
{
    QSettings s;
    s.remove(QStringLiteral("customFilters"));
    s.beginWriteArray(QStringLiteral("customFilters"), list.size());
    for (int i = 0; i < list.size(); ++i) {
        s.setArrayIndex(i);
        s.setValue(QStringLiteral("id"), list[i].id);
        s.setValue(QStringLiteral("name"), list[i].name);
        s.setValue(QStringLiteral("words"), list[i].words.join(QStringLiteral(", ")));
        s.setValue(QStringLiteral("extensions"), list[i].exts.join(QLatin1Char(';')));
    }
    s.endArray();
}

int FilterAliases::saveCustomFilter(CustomFilter f)
{
    QList<CustomFilter> list = customFilters();
    if (f.id <= 0) {
        int next = 1;
        for (const CustomFilter &o : list)
            next = qMax(next, o.id + 1);
        f.id = next;
        list << f;
    } else {
        bool found = false;
        for (CustomFilter &o : list)
            if (o.id == f.id) {
                o = f;
                found = true;
            }
        if (!found)
            list << f;
    }
    writeCustomFilters(list);
    return f.id;
}

void FilterAliases::removeCustomFilter(int id)
{
    QList<CustomFilter> list = customFilters();
    list.removeIf([id](const CustomFilter &f) { return f.id == id; });
    writeCustomFilters(list);
}

QString FilterAliases::validateCustom(const CustomFilter &f)
{
    const QString name = f.name.trimmed();
    if (name.isEmpty())
        return QCoreApplication::translate("FilterAliases", "Give the filter a name.");
    for (const CustomFilter &o : customFilters())
        if (o.id != f.id && o.name.compare(name, Qt::CaseInsensitive) == 0)
            return QCoreApplication::translate("FilterAliases", "You already have a filter called %1.").arg(o.name);
    if (f.words.isEmpty())
        return QCoreApplication::translate("FilterAliases", "Give at least one search shortcut, such as %1.").arg(name.toLower().remove(QLatin1Char(' ')));
    const QString problem = checkWords(f.key(), f.words);
    if (!problem.isEmpty())
        return problem;
    return validateExtensions(f.exts);
}

QString FilterAliases::filterTerm(const QString &data)
{
    if (data.startsWith(QLatin1Char('@'))) {
        for (const CustomFilter &f : customFilters())
            if (f.key() == data)
                return QStringLiteral("ext:") + f.exts.join(QLatin1Char(';'));
        return QString();
    }
    return data.isEmpty() ? data : expand(data);
}

namespace {

struct Tables {
    QHash<QString, QString> kindOf;   // a word (user or built-in) -> built-in kind
    QHash<QString, QString> extsOf;   // a kind the user changed -> "mp4;mkv"
};

// One term from text[i]: its leading `key:` words rewritten. Leaves i after it.
QString expandTerm(const QString &text, int &i, const Tables &t)
{
    const int n = text.size();
    QString out;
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
                const QString kind = t.kindOf.value(lk);
                i = j + 1;
                const QString exts = t.extsOf.value(kind);
                if (!exts.isEmpty()) {
                    // `video:` -> `ext:mp4;mkv`. `ext:` reads the rest of its term
                    // as the list, so text after the kind becomes a second term,
                    // grouped with it so a `!` before still covers both.
                    const QString head = out;
                    const QString rest = expandTerm(text, i, t);
                    const QString ext = head + QStringLiteral("ext:") + exts;
                    return rest.isEmpty() ? ext : QStringLiteral("<%1 %2%3>").arg(ext, head, rest);
                }
                out += kind.isEmpty() ? key : kind;
                out += QLatin1Char(':');
                regex = regex || lk == QLatin1String("regex");
                if (kind.isEmpty() && (!reserved().contains(lk) || takesValue(lk)))
                    keys = false;
                continue;
            }
            keys = false;
        }
        out += d;
        ++i;
    }
    return out;
}

} // namespace

QString FilterAliases::expand(const QString &text)
{
    Tables t;
    for (const QString &k : kinds()) {
        for (const QString &w : aliases(k))
            t.kindOf.insert(w.toLower(), k);
        if (extensionsChanged(k)) {
            t.kindOf.insert(k, k);
            t.extsOf.insert(k, extensions(k).join(QLatin1Char(';')));
        }
    }
    for (const CustomFilter &f : customFilters()) {
        for (const QString &w : f.words)
            t.kindOf.insert(w.toLower(), f.key());
        t.extsOf.insert(f.key(), f.exts.join(QLatin1Char(';')));
    }
    if (t.kindOf.isEmpty())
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
        out += expandTerm(text, i, t);
    }
    return out;
}

FilterKindDialog::FilterKindDialog(const QString &canonical, const QString &label, QWidget *parent)
    : QDialog(parent), m_canonical(canonical)
{
    build(label);
}

FilterKindDialog::FilterKindDialog(const FilterAliases::CustomFilter &f, QWidget *parent)
    : QDialog(parent), m_custom(f)
{
    build(f.name);
}

void FilterKindDialog::build(const QString &label)
{
    const bool custom = m_canonical.isEmpty();
    setWindowTitle(custom && m_custom.id == 0 ? tr("New Filter") : tr("%1 Filter").arg(label));
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(18, 16, 18, 16);
    layout->setSpacing(12);

    auto *form = new QFormLayout;
    form->setSpacing(8);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    auto addHelp = [this, form](const QString &text) {
        auto *help = new QLabel(text, this);
        help->setWordWrap(true);
        help->setForegroundRole(QPalette::PlaceholderText);
        form->addRow(QString(), help);
    };

    if (custom) {
        m_name = new QLineEdit(m_custom.name, this);
        m_name->setPlaceholderText(tr("CAD"));
        form->addRow(tr("&Name:"), m_name);
        addHelp(tr("Shown as a chip next to the built-in filters. Only you see it."));
        m_words = new QLineEdit(m_custom.words.join(QStringLiteral(", ")), this);
        m_words->setPlaceholderText(tr("cad"));
        form->addRow(tr("Search &shortcut:"), m_words);
        addHelp(tr("Type it with a colon anywhere in the search. Separate several with commas."));
        // Suggest the shortcut from the name until the user types one.
        if (m_custom.words.isEmpty())
            connect(m_name, &QLineEdit::textEdited, this, [this](const QString &name) {
                if (!m_words->isModified()) {
                    QString w;
                    for (const QChar c : name)
                        if (c.isLetterOrNumber())
                            w += c.toLower();
                    m_words->setText(w);
                }
            });
    } else {
        const QString words = FilterAliases::aliases(m_canonical).join(QStringLiteral(", "));
        m_words = new QLineEdit(words.isEmpty() ? bare(m_canonical) : words, this);
        m_words->setPlaceholderText(bare(m_canonical));
        form->addRow(tr("Search &shortcut:"), m_words);
        addHelp(tr("Type it with a colon anywhere in the search. Separate several "
                   "with commas. The built-in %1 always works too.").arg(m_canonical));
    }

    if (custom || FilterAliases::hasExtensions(m_canonical)) {
        m_exts = new QPlainTextEdit(this);
        m_exts->setPlainText((custom ? m_custom.exts : FilterAliases::extensions(m_canonical)).join(QStringLiteral(", ")));
        m_exts->setPlaceholderText(tr("dwg, dxf, step, stp, stl"));
        m_exts->setTabChangesFocus(true);
        m_exts->setMinimumHeight(fontMetrics().lineSpacing() * 5);
        form->addRow(tr("&Extensions:"), m_exts);
        if (!custom) {
            auto *reset = new QPushButton(tr("Reset to Defaults"), this);
            reset->setAutoDefault(false);
            connect(reset, &QPushButton::clicked, this, [this] {
                m_exts->setPlainText(FilterAliases::defaultExtensions(m_canonical).join(QStringLiteral(", ")));
            });
            auto *row = new QHBoxLayout;
            row->addWidget(reset);
            row->addStretch(1);
            form->addRow(QString(), row);
        }
    }
    layout->addLayout(form, 1);

    m_error = new QLabel(this);
    m_error->setWordWrap(true);
    m_error->setStyleSheet(QStringLiteral("color: #e5484d;"));
    m_error->hide();
    layout->addWidget(m_error);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    resize(qMax(sizeHint().width(), 520), sizeHint().height());
}

void FilterKindDialog::accept()
{
    const QStringList words = FilterAliases::parse(m_words->text());
    const QStringList exts = m_exts ? FilterAliases::parseExtensions(m_exts->toPlainText()) : QStringList();
    QString problem;
    if (m_canonical.isEmpty()) {
        FilterAliases::CustomFilter f = m_custom;
        f.name = m_name->text().trimmed();
        f.words = words;
        f.exts = exts;
        problem = FilterAliases::validateCustom(f);
        if (problem.isEmpty()) {
            m_custom = f;
            m_custom.id = FilterAliases::saveCustomFilter(f);
        }
    } else {
        problem = FilterAliases::validate(m_canonical, words);
        if (problem.isEmpty() && m_exts)
            problem = FilterAliases::validateExtensions(exts);
        if (problem.isEmpty()) {
            // Only the built-in word is the same as none of the user's own.
            const bool builtinOnly = words.isEmpty() || (words.size() == 1 && words.first().compare(bare(m_canonical), Qt::CaseInsensitive) == 0);
            FilterAliases::setAliases(m_canonical, builtinOnly ? QStringList() : words);
            if (m_exts)
                FilterAliases::setExtensions(m_canonical, exts);
        }
    }
    if (!problem.isEmpty()) {
        m_error->setText(problem);
        m_error->show();
        return;
    }
    QDialog::accept();
}
