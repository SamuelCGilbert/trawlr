#pragma once
#include <QString>
#include <QStringList>

// The words that pick a kind filter from the search box, such as `video:`.
// Each kind filter (the chips and Search menu entries) has its built-in word,
// which the service understands and which always works, plus any words the
// user adds (right-click a chip). The window rewrites the user's words to the
// built-in one before it sends the search, so the service never needs them.
namespace FilterAliases {

// The user's words for the built-in `canonical` word ("video:"), without the
// colon, in the order given. Empty when the user added none.
QStringList aliases(const QString &canonical);

// Saves the user's words for `canonical`; an empty list removes them.
void setAliases(const QString &canonical, const QStringList &words);

// The word to show for `canonical`: the user's first word, else the built-in one
// (both with the colon).
QString primary(const QString &canonical);

// Why `words` cannot be used for `canonical`, or an empty string if they can.
// A word must be letters or digits and must not already mean something else.
QString validate(const QString &canonical, const QStringList &words);

// "vid, movie:" -> {"vid", "movie"}: splits on commas and spaces, drops colons.
QStringList parse(const QString &text);

// `text` with each user word at the start of a term (or after another filter
// word, as in `!vid:` or `case:vid:`) replaced by its built-in word. Quoted
// text is left alone.
QString expand(const QString &text);

} // namespace FilterAliases
