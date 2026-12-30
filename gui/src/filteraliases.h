#pragma once
#include <QDialog>
#include <QString>
#include <QStringList>

class QLineEdit;
class QPlainTextEdit;
class QLabel;

// The kind filters (the chips and Search menu entries, such as `video:`) as the
// user has set them up. Each has its built-in word, which the service
// understands and which always works, plus any words the user adds; and, except
// for folders, the file extensions it matches, which the user may change.
// The window rewrites the user's words and changed extension lists into terms
// the service already reads before it sends the search.
namespace FilterAliases {

// The user's words for the built-in `canonical` word ("video:"), without the
// colon, in the order given. Empty when the user added none.
QStringList aliases(const QString &canonical);

// Saves the user's words for `canonical`; an empty list removes them.
void setAliases(const QString &canonical, const QStringList &words);

// Why `words` cannot be used for `canonical`, or an empty string if they can.
// A word must be letters or digits and must not already mean something else.
QString validate(const QString &canonical, const QStringList &words);

// "vid, movie:" -> {"vid", "movie"}: splits on commas and spaces, drops colons.
QStringList parse(const QString &text);

// Whether the kind matches by extension (every kind but folders), so the user can
// change the list.
bool hasExtensions(const QString &canonical);

// The extensions the service matches for `canonical`, lower case without dots.
QStringList defaultExtensions(const QString &canonical);

// The extensions the kind matches now: the user's list if set, else the default.
QStringList extensions(const QString &canonical);
bool extensionsChanged(const QString &canonical);

// Saves the extensions for `canonical`; the default list removes the change.
void setExtensions(const QString &canonical, const QStringList &exts);

// ".MP4, mkv;webm" -> {"mp4", "mkv", "webm"}.
QStringList parseExtensions(const QString &text);

// Why `exts` cannot be used, or an empty string if they can.
QString validateExtensions(const QStringList &exts);

// Filters the user made (Search > New Filter), such as CAD files. They live
// only in this user's settings. Each matches a list of extensions and is
// picked by its own words, like the built-in kinds.
struct CustomFilter {
    int id = 0;               // stable; 0 for one not saved yet
    QString name;             // "CAD", the chip's text
    QStringList words;        // {"cad"}, without colons
    QStringList exts;         // {"dwg", "step"}
    QString key() const { return QStringLiteral("@%1").arg(id); } // the filter action's data
};
QList<CustomFilter> customFilters();
// Saves `f`, adding it if its id is 0; returns its id.
int saveCustomFilter(CustomFilter f);
void removeCustomFilter(int id);
// Why `f` cannot be saved, or an empty string if it can.
QString validateCustom(const CustomFilter &f);

// The term the chosen chip adds to the search: its built-in word, or an `ext:`
// list for a changed or custom kind. `data` is the filter action's data.
QString filterTerm(const QString &data);

// `text` with each user word at the start of a term (or after another filter
// word, as in `!vid:` or `case:vid:`) replaced by its built-in word, and each
// kind whose extensions the user changed replaced by an `ext:` list. Quoted text
// and `regex:` patterns are left alone.
QString expand(const QString &text);

} // namespace FilterAliases

// Right-click a chip: the words and extensions of one kind filter, or the
// name, words and extensions of a filter of the user's own.
class FilterKindDialog : public QDialog {
    Q_OBJECT
public:
    // A built-in kind ("video:").
    FilterKindDialog(const QString &canonical, const QString &label, QWidget *parent = nullptr);
    // A filter of the user's own; id 0 makes a new one.
    explicit FilterKindDialog(const FilterAliases::CustomFilter &f, QWidget *parent = nullptr);
    void accept() override;
    // After accept(): the custom filter's id.
    int savedId() const { return m_custom.id; }

private:
    void build(const QString &label);

    QString m_canonical;            // empty for a custom filter
    FilterAliases::CustomFilter m_custom;
    QLineEdit *m_name = nullptr;
    QLineEdit *m_words;
    QPlainTextEdit *m_exts = nullptr;
    QLabel *m_error;
};
