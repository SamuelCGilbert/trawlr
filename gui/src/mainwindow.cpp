#include "mainwindow.h"

#include "fileops.h"
#include "filteraliases.h"
#include "optionsdialog.h"
#include "remotedownload.h"
#include "resultstore.h"
#include "icons.h"
#include "resultsview.h"
#include "terminal.h"
#include "theme.h"
#include "widgets.h"
#include "windowactivation.h"
#include "platform.h"

#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDir>
#include <QDateTime>
#include <QDialog>
#include <QDrag>
#include <QFile>
#include <QFrame>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPointer>
#include <QProgressBar>
#include <QPalette>
#include <QRegularExpression>
#include <QSettings>
#include <QStyleHints>
#include <QStatusBar>
#include <QSystemTrayIcon>
#include <QWindow>
#include <algorithm>
#include <memory>
#include <QUrl>
#include <QVBoxLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QScrollArea>
#include <QToolButton>

static const char *const kColumnSort[] = {"name", "path", "size", "date"};

// Most recently used first. Entries disappear by themselves when a window is deleted.
static QList<QPointer<MainWindow>> &windows()
{
    static QList<QPointer<MainWindow>> list;
    return list;
}

static MainWindow *lastUsedWindow()
{
    for (const QPointer<MainWindow> &w : std::as_const(windows()))
        if (w)
            return w;
    return nullptr;
}

// The plain words of a search, for bolding in the Name column. Anything with
// an operator or a `name:` prefix is not a plain word and is left alone.
static QStringList highlightTerms(const QString &text, bool regex)
{
    QStringList terms;
    if (regex)
        return terms;
    static const QRegularExpression split(QStringLiteral("\"([^\"]*)\"|([^\\s|<>]+)"));
    auto it = split.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        QString t = m.captured(1).isEmpty() ? m.captured(2) : m.captured(1);
        if (t.isEmpty() || t.startsWith(QLatin1Char('!')) || t.contains(QLatin1Char(':')))
            continue;
        // For a path term, what can show up in a name is its last component.
        t = t.section(QRegularExpression(QStringLiteral("[/\\\\]")), -1);
        for (const QString &piece : t.split(QRegularExpression(QStringLiteral("[*?]")), Qt::SkipEmptyParts))
            terms.append(piece);
    }
    return terms;
}

// Whether the search has `excluded:`, which the service reads as "look in the
// excluded folders too". With regex on, the whole box is one pattern.
static bool searchesExcluded(const QueryParams &p)
{
    if (p.regex)
        return false;
    static const QRegularExpression re(QStringLiteral("(?:^|[\\s<|!:])(?:with)?excluded:"), QRegularExpression::CaseInsensitiveOption);
    return re.match(p.text).hasMatch();
}

MainWindow::MainWindow(const QString &initialSearch, QWidget *parent) : QMainWindow(parent)
{
    Theme::ensure();
    m_client = new Client(this);
    m_store = new ResultStore(m_client, this);

    auto *central = new QWidget(this);
    auto *layout = new QVBoxLayout(central);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // Top: the search field and the menu button, then the kind filters.
    auto *header = new QWidget(central);
    auto *headerLayout = new QVBoxLayout(header);
    headerLayout->setContentsMargins(14, 12, 14, 10);
    headerLayout->setSpacing(10);
    auto *top = new QHBoxLayout;
    top->setSpacing(6);
    m_searchBox = new SearchBox(header);
    m_search = m_searchBox->edit();
    m_search->setPlaceholderText(tr("Search files and folders"));
    m_search->installEventFilter(this);
    top->addWidget(m_searchBox, 1);
    m_menuButton = new QToolButton(header);
    m_menuButton->setIcon(Icons::icon(Icons::Menu, Icons::Dim));
    m_menuButton->setIconSize(QSize(20, 20));
    m_menuButton->setFixedSize(42, 42);
    m_menuButton->setToolTip(tr("Menu"));
    m_menuButton->setPopupMode(QToolButton::InstantPopup);
    m_menuButton->setFocusPolicy(Qt::NoFocus);
    top->addWidget(m_menuButton);
    headerLayout->addLayout(top);
    m_chipRow = new QHBoxLayout;
    m_chipRow->setContentsMargins(2, 0, 0, 0);
    m_chipRow->setSpacing(6);
    headerLayout->addLayout(m_chipRow);

    m_busy = new BusyBar(central);
    m_view = new ResultsView(m_store, central);
    m_view->installEventFilter(this);
    m_notice = buildPrivacyNotice(central);
    layout->addWidget(header);
    layout->addWidget(m_notice);
    m_downloadArea = new QVBoxLayout;
    layout->addLayout(m_downloadArea);
    layout->addWidget(m_busy);
    layout->addWidget(m_view, 1);
    setCentralWidget(central);

    // Footer: what is listed or selected, how long the search took, and the index.
    m_countLabel = new QLabel(this);
    m_countLabel->setTextFormat(Qt::PlainText);
    m_timeLabel = new QLabel(this);
    m_timeLabel->setObjectName("queryTime");
    m_timeLabel->setTextFormat(Qt::PlainText);
    m_pill = new StatusPill(this);
    statusBar()->setSizeGripEnabled(false);
    statusBar()->setContentsMargins(8, 0, 8, 0);
    statusBar()->addWidget(m_countLabel);
    statusBar()->addWidget(m_timeLabel, 1);
    statusBar()->addPermanentWidget(m_pill);
    connect(m_pill, &StatusPill::clicked, this, [this] {
        if (m_client->isConnected()) {
            m_wantStatusDialog = true;
            m_client->requestStatus();
        }
    });
    connect(m_store, &ResultStore::busyChanged, m_busy, &BusyBar::setBusy);

    buildMenus();

    QSettings s;
    m_matchCase->setChecked(s.value("search/matchCase", false).toBool());
    m_wholeWord->setChecked(s.value("search/wholeWord", false).toBool());
    m_matchPath->setChecked(s.value("search/matchPath", true).toBool());
    m_regex->setChecked(s.value("search/regex", false).toBool());
    setSort(s.value("view/sort", "name").toString(), s.value("view/descending", false).toBool());
    resize(1100, 700);
    setMinimumSize(560, 360);
    restoreGeometry(s.value("window/geometry").toByteArray());
    // Another window at the same place would hide the first completely.
    if (lastUsedWindow())
        move(pos() + QPoint(32, 32));
    windows().prepend(this);
    m_view->header()->restoreState(s.value("view/columns").toByteArray());
    m_view->setAutoFitColumns(OptionsDialog::autoFitColumns());
    m_view->header()->setSortIndicatorShown(true);
    m_view->header()->setSectionsClickable(true);

    connect(m_search, &QLineEdit::textChanged, this, &MainWindow::runSearch);
    const QList<QPair<QAction *, QString>> switches = {
        {m_matchCase, "search/matchCase"}, {m_wholeWord, "search/wholeWord"}, {m_matchPath, "search/matchPath"}, {m_regex, "search/regex"}};
    for (const auto &sw : switches) {
        QAction *a = sw.first;
        const QString key = sw.second;
        connect(a, &QAction::toggled, this, &MainWindow::runSearch);
        // Saved at once: with the tray, a window may never be closed, and
        // the next window or start should find the switch as it was left.
        connect(a, &QAction::toggled, this, [key](bool on) { QSettings().setValue(key, on); });
    }

    connect(m_view, &ResultsView::activated, this, &MainWindow::activate);
    connect(m_view, &ResultsView::selectionChanged, this, &MainWindow::updateStatusBar);
    connect(m_view, &ResultsView::contextMenuRequested, this, &MainWindow::showContextMenu);
    connect(m_view, &ResultsView::dragRequested, this, &MainWindow::startDrag);
    // Queued: the editor may close inside a click on another row, and any
    // message about the rename should come after that click is done.
    connect(m_view, &ResultsView::renameRequested, this, &MainWindow::renameItem, Qt::QueuedConnection);
    connect(m_view, &ResultsView::textTyped, this, [this](const QString &t) {
        m_search->setFocus();
        m_search->insert(t);
    });
    connect(m_view, &ResultsView::sortRequested, this, [this](int column) {
        const QString key = QLatin1String(kColumnSort[column]);
        // Biggest and newest first is what one wants from those columns.
        const bool descFirst = key == QLatin1String("size") || key == QLatin1String("date");
        setSort(key, key == m_sortKey ? !m_desc : descFirst);
        runSearch();
    });

    connect(m_store, &ResultStore::statsChanged, this, &MainWindow::updateStatusBar);
    connect(m_store, &ResultStore::statsChanged, this, [this] {
        if (m_store->indexState() != QLatin1String("ready") && !m_statusTimer.isActive())
            m_statusTimer.start();
    });

    // The daemon says "your results changed" once; re-run the search a moment
    // later, less eagerly the more expensive the search is.
    m_refreshTimer.setSingleShot(true);
    connect(&m_refreshTimer, &QTimer::timeout, m_store, &ResultStore::refresh);
    connect(m_client, &Client::indexChanged, this, [this] {
        if (!m_refreshTimer.isActive())
            m_refreshTimer.start(qBound(120, int(m_store->lastMs() * 6), 3000));
    });

    m_statusTimer.setInterval(1000);
    connect(&m_statusTimer, &QTimer::timeout, m_client, &Client::requestStatus);
    connect(m_client, &Client::statusReply, this, [this](const QJsonObject &st) {
        m_indexState = st.value("state").toString();
        m_remoteInfo.clear();
        for (const QJsonValue &v : st.value("remotes").toArray())
            m_remoteInfo.insert(v.toObject().value("name").toString(), v.toObject());
        m_scanned = qint64(st.value("scanned").toDouble());
        // macOS keeps some folders from trawlrd until it has Full Disk Access.
        const bool private_ = st.value("needs_full_disk_access").toBool();
        m_notice->setVisible(private_ && !m_noticeDismissed);
        if (private_)
            QTimer::singleShot(15000, m_client, &Client::requestStatus);
        if (m_indexState != QLatin1String("scanning") && m_indexState != QLatin1String("checking") && m_indexState != QLatin1String("starting"))
            m_statusTimer.stop();
        updateIndexPill();
        updateStatusBar();
        if (m_wantStatusDialog) {
            m_wantStatusDialog = false;
            showIndexStatus(st);
        }
    });
    connect(m_client, &Client::connectedChanged, this, [this](bool up) {
        m_refusal.clear();
        if (up) {
            m_client->requestStatus();
            m_statusTimer.start();
        } else {
            m_statusTimer.stop();
            m_indexState.clear();
        }
        updateIndexPill();
        updateStatusBar();
    });
    connect(m_client, &Client::refused, this, [this](const QString &msg) {
        m_refusal = msg;
        updateIndexPill();
        updateStatusBar();
    });

    updateTrayIcon();

    m_search->setText(initialSearch);
    runSearch();
    m_client->start();
    m_search->setFocus();
    updateIndexPill();
    updateStatusBar();
}

void MainWindow::buildMenus()
{
    // Every action with an id can be given another key in Tools > Options.
    auto reg = [this](QMenu *menu, const QString &id, QAction *a, const QKeySequence &key) {
        m_commands.append({id, a, key.isEmpty() ? Shortcuts::Keys() : Shortcuts::Keys{key}, menu->title().remove(QLatin1Char('&')) + QStringLiteral(" > ") + a->text().remove(QLatin1Char('&'))});
    };
    auto add = [this, reg](QMenu *menu, const QString &id, const QString &text, const QKeySequence &key, std::function<void()> fn, bool needsSelection = false) {
        QAction *a = menu->addAction(text);
        connect(a, &QAction::triggered, this, fn);
        if (needsSelection)
            m_selectionActions.append(a);
        reg(menu, id, a, key);
        return a;
    };

    QMenu *file = menuBar()->addMenu(tr("&File"));
    // Return itself is handled by the list and the search box, so that it
    // keeps working as "accept" inside dialogs.
    add(file, "file.newWindow", tr("&New Window"), QKeySequence(Qt::CTRL | Qt::Key_N), [] { openNew(QString()); })->setIcon(QIcon::fromTheme("window-new"));
    file->addSeparator();
    add(file, "file.open", tr("&Open"), QKeySequence(), [this] { openSelected(); }, true)->setIcon(QIcon::fromTheme("document-open"));
    if (Platform::hasOpenWith())
        m_openWith = add(file, "file.openWith", tr("Open &With…"), QKeySequence(), [this] { openWithSelected(); }, true);
    add(file, "file.openAndHide", tr("Open and &Hide Window"), QKeySequence(Qt::SHIFT | Qt::Key_Return), [this] { openAndHide(); });
    add(file, "file.openFolder", tr("Open Containing &Folder"), QKeySequence(Qt::CTRL | Qt::Key_Return), [this] { openContainingFolder(); }, true)->setIcon(QIcon::fromTheme("document-open-folder"));
    add(file, "file.openTerminal", tr("Open in &Terminal"), QKeySequence(Qt::CTRL | Qt::Key_T), [this] { openInTerminal(); }, true)->setIcon(QIcon::fromTheme("utilities-terminal"));
    add(file, "file.runTerminal", tr("R&un in Terminal"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_T), [this] { runInTerminal(); }, true)->setIcon(QIcon::fromTheme("system-run", QIcon::fromTheme("utilities-terminal")));
    file->addSeparator();
    add(file, "file.copy", tr("&Copy"), QKeySequence(QKeySequence::Copy), [this] { copyFiles(); }, true)->setIcon(QIcon::fromTheme("edit-copy"));
    add(file, "file.copyPath", tr("Copy Full &Path"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_C), [this] { copyPaths(false); }, true);
    add(file, "file.copyName", tr("Copy &Name"), QKeySequence(), [this] { copyPaths(true); }, true);
    file->addSeparator();
    add(file, "file.rename", tr("Rena&me"), QKeySequence(Qt::Key_F2), [this] { renameSelected(); }, true)->setIcon(QIcon::fromTheme("edit-rename"));
    m_trash = add(file, "file.trash", tr("Move to &Trash"), QKeySequence(Qt::Key_Delete), [this] { trashSelected(); }, true);
    m_trash->setIcon(QIcon::fromTheme("user-trash"));
    add(file, "file.properties", tr("P&roperties"), QKeySequence(Qt::ALT | Qt::Key_Return), [this] { showProperties(); }, true)->setIcon(QIcon::fromTheme("document-properties"));
    file->addSeparator();
    add(file, "file.quit", tr("&Quit"), QKeySequence(QKeySequence::Quit), [this] { close(); })->setIcon(QIcon::fromTheme("application-exit"));

    QMenu *edit = menuBar()->addMenu(tr("&Edit"));
    add(edit, "edit.selectAll", tr("Select &All"), QKeySequence(), [this] { m_view->selectAll(); m_view->setFocus(); });
    add(edit, "edit.focusSearch", tr("&Focus Search Box"), QKeySequence(Qt::CTRL | Qt::Key_F), [this] { m_search->setFocus(); m_search->selectAll(); });
    m_commands.last().defaultKeys << QKeySequence(Qt::CTRL | Qt::Key_L); // as in a browser's address bar

    QMenu *search = menuBar()->addMenu(tr("&Search"));
    auto toggle = [search, reg](const QString &id, const QString &text, const QKeySequence &key) {
        QAction *a = search->addAction(text);
        a->setCheckable(true);
        reg(search, id, a, key);
        return a;
    };
    m_matchCase = toggle("search.matchCase", tr("Match &Case"), QKeySequence(Qt::CTRL | Qt::Key_I));
    m_wholeWord = toggle("search.wholeWord", tr("Match Whole &Word"), QKeySequence(Qt::CTRL | Qt::Key_B));
    m_matchPath = toggle("search.matchPath", tr("Match &Path"), QKeySequence(Qt::CTRL | Qt::Key_U));
    m_regex = toggle("search.regex", tr("Enable &Regex"), QKeySequence(Qt::CTRL | Qt::Key_R));
    search->addSeparator();
    m_filterGroup = new QActionGroup(this);
    const QList<QPair<QString, QString>> filters = {
        {tr("A&ll"), QString()}, {tr("&Audio"), "audio:"}, {tr("C&ompressed"), "zip:"}, {tr("&Document"), "doc:"},
        {tr("E&xecutable"), "exe:"},    {tr("&Folder"), "folder:"}, {tr("P&icture"), "pic:"},   {tr("&Video"), "video:"},
    };
    for (const auto &f : filters) {
        QAction *a = search->addAction(f.first);
        a->setCheckable(true);
        a->setData(f.second);
        m_filterGroup->addAction(a);
        reg(search, QStringLiteral("filter.") + (f.second.isEmpty() ? QStringLiteral("all") : f.second.chopped(1)), a, QKeySequence());
        connect(a, &QAction::triggered, this, &MainWindow::runSearch);
    }
    m_filterGroup->actions().first()->setChecked(true);
    search->setToolTipsVisible(true);
    m_searchMenu = search;
    // Filters of the user's own go here, before New Filter (rebuildCustomFilters).
    m_newFilter = search->addAction(tr("&New Filter..."));
    reg(search, QStringLiteral("filter.new"), m_newFilter, QKeySequence());
    connect(m_newFilter, &QAction::triggered, this, [this] { editCustomFilter(0); });

    QMenu *view = menuBar()->addMenu(tr("&View"));
    QMenu *sort = view->addMenu(tr("&Sort By"));
    m_sortGroup = new QActionGroup(this);
    const QList<QPair<QString, QString>> sorts = {
        {tr("&Name"), "name"}, {tr("&Path"), "path"}, {tr("&Size"), "size"}, {tr("&Date Modified"), "date"}, {tr("&Extension"), "ext"},
    };
    for (const auto &k : sorts) {
        QAction *a = sort->addAction(k.first);
        a->setCheckable(true);
        a->setData(k.second);
        m_sortGroup->addAction(a);
        reg(sort, QStringLiteral("sort.") + k.second, a, QKeySequence());
        connect(a, &QAction::triggered, this, [this, a] { setSort(a->data().toString(), m_desc); runSearch(); });
    }
    sort->addSeparator();
    m_sortDesc = sort->addAction(tr("D&escending"));
    m_sortDesc->setCheckable(true);
    reg(sort, "sort.descending", m_sortDesc, QKeySequence());
    connect(m_sortDesc, &QAction::triggered, this, [this](bool on) { setSort(m_sortKey, on); runSearch(); });

    // Light/dark: "system" follows the desktop and tracks changes to it.
    QMenu *theme = view->addMenu(tr("&Theme"));
    m_themeGroup = new QActionGroup(this);
    const QString saved = OptionsDialog::theme();
    const QList<QPair<QString, QString>> themes = {{tr("&System"), "system"}, {tr("&Light"), "light"}, {tr("&Dark"), "dark"}};
    for (const auto &t : themes) {
        QAction *a = theme->addAction(t.first);
        a->setCheckable(true);
        a->setData(t.second);
        a->setChecked(t.second == saved);
        m_themeGroup->addAction(a);
        connect(a, &QAction::triggered, this, [key = t.second] {
            applyTheme(key);
            applySettingsToAll(false); // the other windows' menus
        });
    }
    view->addSeparator();
    m_autoFitColumns = add(view, "view.autoFitColumns", tr("&Fit Columns to Contents"), QKeySequence(), [this] {
        QSettings().setValue("view/autoFitColumns", m_autoFitColumns->isChecked());
        applySettingsToAll(false);
    });
    m_autoFitColumns->setCheckable(true);
    m_autoFitColumns->setChecked(OptionsDialog::autoFitColumns());
#ifndef Q_OS_MACOS
    m_showMenuBar = add(view, "view.menuBar", tr("Show &Menu Bar"), QKeySequence(Qt::CTRL | Qt::Key_M), [this] {
        QSettings().setValue("view/menuBar", m_showMenuBar->isChecked());
        applySettingsToAll(false);
    });
    m_showMenuBar->setCheckable(true);
    m_showMenuBar->setChecked(Theme::showMenuBar());
#endif

    QMenu *tools = menuBar()->addMenu(tr("&Tools"));
    QAction *options = add(tools, "tools.options", tr("&Options…"), QKeySequence(Qt::CTRL | Qt::Key_Comma), [this] { showOptions(); });
    options->setIcon(QIcon::fromTheme("configure"));

    QMenu *index = menuBar()->addMenu(tr("&Index"));
    add(index, "index.status", tr("&Status…"), QKeySequence(), [this] { m_wantStatusDialog = true; m_client->requestStatus(); });
    add(index, "index.check", tr("&Check Against Disk Now"), QKeySequence(), [this] { m_client->requestRescan(false); m_statusTimer.start(); });
    add(index, "index.rebuild", tr("&Rebuild From Scratch"), QKeySequence(), [this] {
        if (QMessageBox::question(this, tr("Rebuild index"), tr("Throw the index away and scan every folder again?")) == QMessageBox::Yes) {
            m_client->requestRescan(true);
            m_statusTimer.start();
        }
    });

    QMenu *help = menuBar()->addMenu(tr("&Help"));
    QAction *syntax = add(help, "help.syntax", tr("Search &Syntax"), QKeySequence(Qt::Key_F1), [this] { showSyntaxHelp(); });
    QAction *about = add(help, "help.about", tr("&About"), QKeySequence(), [this] {
        QMessageBox box(this);
        box.setWindowTitle(tr("About"));
        box.setIconPixmap(QApplication::windowIcon().pixmap(QSize(72, 72), devicePixelRatioF()));
        box.setTextFormat(Qt::RichText);
        box.setText(tr("<h2 style='margin-bottom:2px'>Trawlr</h2><p>Version %1</p>"
                       "<p>Instant file search with a live, always-current index.</p>"
                       "<p style='color:%2'>Inspired by voidtools' Everything for Windows. Not affiliated with voidtools.</p>")
                        .arg(QApplication::applicationVersion(), Theme::colors().textDim.name()));
        box.exec();
    });

    // Every command also belongs to the window itself, so its key works
    // while the menu bar is hidden.
    for (const Command &c : std::as_const(m_commands))
        addAction(c.action);

    // The menu behind the button next to the search field: the commands one
    // looks for there, and the full menus one level down.
    auto *main = new QMenu(this);
    main->addAction(m_commands.first().action); // New Window
    main->addSeparator();
    main->addMenu(search);
    main->addMenu(sort);
    main->addMenu(theme);
    main->addAction(m_autoFitColumns);
    if (m_showMenuBar)
        main->addAction(m_showMenuBar);
    main->addSeparator();
    main->addMenu(index);
    main->addAction(options);
    main->addSeparator();
    main->addAction(syntax);
    main->addAction(about);
    main->addSeparator();
    for (const Command &c : std::as_const(m_commands))
        if (c.id == QLatin1String("file.quit"))
            main->addAction(c.action);
    m_menuButton->setMenu(main);
    menuBar()->setVisible(Theme::showMenuBar());

    m_searchBox->addToggle(m_matchCase, Icons::MatchCase, tr("Match case"));
    m_searchBox->addToggle(m_wholeWord, Icons::WholeWord, tr("Match whole words"));
    m_searchBox->addToggle(m_matchPath, Icons::MatchPath, tr("Match the full path, not just the name"));
    m_searchBox->addToggle(m_regex, Icons::Regex, tr("Regular expression"));
    buildChips();

    applyShortcuts();
}

void MainWindow::buildChips()
{
    // The kind filters of the Search menu, as a row of chips.
    const QList<QPair<QString, QString>> chips = {
        {tr("All"), QString()},          {tr("Folders"), "folder:"}, {tr("Documents"), "doc:"}, {tr("Pictures"), "pic:"},
        {tr("Audio"), "audio:"},         {tr("Video"), "video:"},    {tr("Archives"), "zip:"},  {tr("Programs"), "exe:"},
    };
    for (const auto &chip : chips) {
        for (QAction *a : m_filterGroup->actions())
            if (a->data().toString() == chip.second) {
                m_chipRow->addWidget(makeChip(a, chip.first, chip.second));
                break;
            }
    }
    m_chipRow->addStretch(1);
    rebuildCustomFilters();
}

QToolButton *MainWindow::makeChip(QAction *action, const QString &label, const QString &key)
{
    auto *b = new QToolButton(this);
    b->setObjectName("chip");
    b->setText(label);
    b->setCheckable(true);
    b->setChecked(action->isChecked());
    b->setFocusPolicy(Qt::NoFocus);
    b->setCursor(Qt::PointingHandCursor);
    connect(b, &QToolButton::clicked, action, [b, action] {
        b->setChecked(true); // clicking the chosen chip again keeps it chosen
        action->trigger();
        if (!action->isChecked())
            action->setChecked(true);
    });
    connect(action, &QAction::toggled, b, &QToolButton::setChecked);
    // Right-click to change the filter, or to make one of your own.
    b->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(b, &QWidget::customContextMenuRequested, this, [this, b, key, label](const QPoint &pos) {
        QMenu menu(this);
        if (key.startsWith(QLatin1Char('@'))) {
            const int id = key.mid(1).toInt();
            menu.addAction(tr("Edit Filter..."), this, [this, id] { editCustomFilter(id); });
            menu.addAction(tr("Delete Filter"), this, [this, id] { deleteCustomFilter(id); });
        } else if (!key.isEmpty()) {
            menu.addAction(FilterAliases::hasExtensions(key) ? tr("Edit Shortcut and Extensions...") : tr("Edit Shortcut..."), this,
                           [this, key, label] { editFilterShortcut(key, label); });
            QAction *reset = menu.addAction(tr("Reset to Defaults"), this, [this, key] {
                FilterAliases::setAliases(key, {});
                FilterAliases::setExtensions(key, FilterAliases::defaultExtensions(key));
                applySettingsToAll(false);
                runSearch();
            });
            reset->setEnabled(!FilterAliases::aliases(key).isEmpty() || FilterAliases::extensionsChanged(key));
        }
        if (!menu.isEmpty())
            menu.addSeparator();
        menu.addAction(tr("New Filter..."), this, [this] { editCustomFilter(0); });
        menu.exec(b->mapToGlobal(pos));
    });
    m_chips.append({b, key, label});
    return b;
}

void MainWindow::rebuildCustomFilters()
{
    if (!m_newFilter)
        return;
    QAction *checked = m_filterGroup->checkedAction();
    const QString checkedKey = checked ? checked->data().toString() : QString();
    // Drop the old chips and menu entries.
    for (int i = m_chips.size() - 1; i >= 0; --i)
        if (m_chips[i].canonical.startsWith(QLatin1Char('@'))) {
            // Later: this may run from the chip's own right-click menu.
            m_chipRow->removeWidget(m_chips[i].button);
            m_chips[i].button->hide();
            m_chips[i].button->deleteLater();
            m_chips.removeAt(i);
        }
    for (QAction *a : std::as_const(m_customActions)) {
        m_filterGroup->removeAction(a);
        m_searchMenu->removeAction(a);
        a->deleteLater();
    }
    m_customActions.clear();

    bool stillChecked = !checkedKey.startsWith(QLatin1Char('@'));
    for (const FilterAliases::CustomFilter &f : FilterAliases::customFilters()) {
        auto *a = new QAction(f.name, this);
        a->setCheckable(true);
        a->setData(f.key());
        m_filterGroup->addAction(a);
        m_searchMenu->insertAction(m_newFilter, a);
        connect(a, &QAction::triggered, this, &MainWindow::runSearch);
        m_customActions.append(a);
        if (f.key() == checkedKey) {
            a->setChecked(true);
            stillChecked = true;
        }
        // Before the stretch at the end of the row.
        m_chipRow->insertWidget(m_chipRow->count() - 1, makeChip(a, f.name, f.key()));
    }
    // The chosen filter was deleted: show everything again.
    if (!stillChecked) {
        m_filterGroup->actions().first()->setChecked(true);
        runSearch();
    }
    updateFilterTips();
}

void MainWindow::editCustomFilter(int id)
{
    FilterAliases::CustomFilter f;
    for (const FilterAliases::CustomFilter &o : FilterAliases::customFilters())
        if (o.id == id)
            f = o;
    FilterKindDialog dlg(f, this);
    if (dlg.exec() != QDialog::Accepted)
        return;
    applySettingsToAll(false);
    // A new filter is chosen right away, so you see what it finds.
    if (id == 0)
        for (QAction *a : std::as_const(m_customActions))
            if (a->data().toString() == QStringLiteral("@%1").arg(dlg.savedId()))
                a->setChecked(true);
    runSearch();
}

void MainWindow::deleteCustomFilter(int id)
{
    QString name;
    for (const FilterAliases::CustomFilter &o : FilterAliases::customFilters())
        if (o.id == id)
            name = o.name;
    if (QMessageBox::question(this, tr("Delete Filter"), tr("Delete your %1 filter?").arg(name)) != QMessageBox::Yes)
        return;
    FilterAliases::removeCustomFilter(id);
    applySettingsToAll(false);
    runSearch();
}

void MainWindow::updateFilterTips()
{
    // "Type video: anywhere in the search", with the user's own words first.
    auto tip = [](const QString &canonical) {
        if (canonical.isEmpty())
            return tr("Show every kind of item");
        if (canonical.startsWith(QLatin1Char('@'))) {
            for (const FilterAliases::CustomFilter &f : FilterAliases::customFilters())
                if (f.key() == canonical) {
                    QStringList words;
                    for (const QString &w : f.words)
                        words << w + QLatin1Char(':');
                    return tr("Shortcut: type %1 anywhere in the search").arg(words.join(tr(" or "))) + QLatin1Char('\n')
                        + tr("Matches %n extension(s)", nullptr, f.exts.size());
                }
            return QString();
        }
        QStringList words;
        for (const QString &w : FilterAliases::aliases(canonical))
            words << w + QLatin1Char(':');
        if (!words.contains(canonical, Qt::CaseInsensitive))
            words << canonical;
        QString t = tr("Shortcut: type %1 anywhere in the search").arg(words.join(tr(" or ")));
        if (FilterAliases::extensionsChanged(canonical))
            t += QLatin1Char('\n') + tr("Matches your %n extension(s)", nullptr, FilterAliases::extensions(canonical).size());
        return t;
    };
    for (const Chip &c : std::as_const(m_chips))
        c.button->setToolTip(tip(c.canonical) + QLatin1Char('\n')
                             + (c.canonical.isEmpty() ? tr("Right-click to make a filter of your own")
                                                      : tr("Right-click to change it or make a filter of your own")));
    for (QAction *a : m_filterGroup->actions())
        a->setToolTip(tip(a->data().toString()));
}

void MainWindow::editFilterShortcut(const QString &canonical, const QString &label)
{
    FilterKindDialog dlg(canonical, label, this);
    if (dlg.exec() != QDialog::Accepted)
        return;
    applySettingsToAll(false);
    runSearch();
}

QList<CommandInfo> MainWindow::commands() const
{
    QList<CommandInfo> out;
    for (const Command &c : m_commands)
        out.append({c.id, c.label, c.defaultKeys});
    return out;
}

void MainWindow::applyShortcuts()
{
    for (const Command &c : std::as_const(m_commands))
        c.action->setShortcuts(Shortcuts::effective(c.id, c.defaultKeys));
}

void MainWindow::applySettings(bool searchSwitches)
{
    applyShortcuts();
    rebuildCustomFilters();
    const QString theme = OptionsDialog::theme();
    for (QAction *a : m_themeGroup->actions())
        a->setChecked(a->data().toString() == theme);
    menuBar()->setVisible(Theme::showMenuBar());
    if (m_showMenuBar)
        m_showMenuBar->setChecked(Theme::showMenuBar());
    const bool fit = OptionsDialog::autoFitColumns();
    if (m_autoFitColumns)
        m_autoFitColumns->setChecked(fit);
    if (fit != m_view->autoFitColumns())
        m_view->setAutoFitColumns(fit);
    if (searchSwitches) {
        QSettings s;
        m_matchCase->setChecked(s.value("search/matchCase", false).toBool());
        m_wholeWord->setChecked(s.value("search/wholeWord", false).toBool());
        m_matchPath->setChecked(s.value("search/matchPath", true).toBool());
        m_regex->setChecked(s.value("search/regex", false).toBool());
    }
    // A switch that changed has searched again already.
    if (m_store->params().exclude != OptionsDialog::excludedFolders())
        runSearch();
}

void MainWindow::showOptions(const QString &page)
{
    // The Search page shows this window's switches.
    QSettings s;
    s.setValue("search/matchCase", m_matchCase->isChecked());
    s.setValue("search/wholeWord", m_wholeWord->isChecked());
    s.setValue("search/matchPath", m_matchPath->isChecked());
    s.setValue("search/regex", m_regex->isChecked());

    OptionsDialog dlg(commands(), this);
    if (!page.isEmpty())
        dlg.showPage(page);
    connect(&dlg, &OptionsDialog::applied, this, [] {
        applyTheme(OptionsDialog::theme());
        applySettingsToAll();
    });
    dlg.exec();
}

void MainWindow::applySettingsToAll(bool searchSwitches)
{
    updateTrayIcon();
    for (const QPointer<MainWindow> &w : std::as_const(windows()))
        if (w)
            w->applySettings(searchSwitches);
}

MainWindow *MainWindow::openNew(const QString &search)
{
    auto *w = new MainWindow(search);
    w->setAttribute(Qt::WA_DeleteOnClose);
    w->show();
    return w;
}

void MainWindow::handleLaunch(const LaunchRequest &r)
{
    // Toggle acts on the window you used last, whether or not more are allowed.
    MainWindow *w = r.newWindow || (!r.toggle && OptionsDialog::allowMultipleWindows()) ? nullptr : lastUsedWindow();
    if (!w) {
        openNew(r.search)->bringToFront(r.activationToken);
        return;
    }
    if (r.toggle && r.search.isEmpty() && w->isVisible() && !w->isMinimized() && w->isActiveWindow()) {
        w->hideAway(r.activationToken);
        return;
    }
    if (!r.search.isEmpty())
        w->m_search->setText(r.search);
    else if (OptionsDialog::clearSearchOnShow())
        w->m_search->clear();
    w->m_search->setFocus();
    w->m_search->selectAll(); // typing replaces the old search
    w->bringToFront(r.activationToken);
}

static bool onWayland()
{
    return QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
}

void MainWindow::bringToFront(const QString &activationToken)
{
    WindowActivation::setDockIcon(true);
    WindowActivation::activateApp();
    if (isMinimized())
        setWindowState(windowState() & ~Qt::WindowMinimized);
    show();
    raise();
    activateWithToken(activationToken);
    // From the background, the above may be refused (always, on Wayland). If
    // the window is still not the active one a moment later, ask KDE's window
    // manager directly. Twice, because a new window needs a moment to appear.
    for (int delay : {150, 600}) {
        QTimer::singleShot(delay, this, [this] {
            if (isVisible() && !isActiveWindow())
                WindowActivation::viaKWin(windowTitle());
        });
    }
}

void MainWindow::activateWithToken(const QString &token)
{
    if (token.isEmpty() || !onWayland()) {
        activateWindow();
        return;
    }
    // Qt hands XDG_ACTIVATION_TOKEN to the desktop with the next activation
    // request. A window that was hidden is not on screen for a moment after
    // show(), and the desktop cannot activate what it has not got yet.
    auto attempt = std::make_shared<int>(0);
    auto *timer = new QTimer(this);
    timer->setInterval(20);
    // True once done (activated, or given up after 1.5 s).
    auto step = [this, timer, token, attempt] {
        QWindow *win = windowHandle();
        if (!(win && win->isExposed()) && ++*attempt < 75)
            return false;
        timer->deleteLater();
        if (!win || !isVisible())
            return true;
        qputenv("XDG_ACTIVATION_TOKEN", token.toUtf8());
        win->requestActivate();
        qunsetenv("XDG_ACTIVATION_TOKEN"); // used or not, it is good for one request only
        return true;
    };
    if (!step()) {
        connect(timer, &QTimer::timeout, this, step);
        timer->start();
    }
}

void MainWindow::hideAway(const QString &activationToken)
{
    // Spend the launch token on the window before it goes, or KDE keeps
    // bouncing the launch icon until it gives up waiting.
    if (!activationToken.isEmpty() && onWayland() && windowHandle() && windowHandle()->isExposed()) {
        qputenv("XDG_ACTIVATION_TOKEN", activationToken.toUtf8());
        windowHandle()->requestActivate();
        qunsetenv("XDG_ACTIVATION_TOKEN");
    }
    hide();
    updateDockIcon();
}

void MainWindow::updateDockIcon()
{
    // Without a tray icon the Dock is the way back to a hidden window.
    bool shown = !OptionsDialog::showTrayIcon() || !QSystemTrayIcon::isSystemTrayAvailable();
    for (const QPointer<MainWindow> &w : std::as_const(windows()))
        shown = shown || (w && w->isVisible());
    WindowActivation::setDockIcon(shown);
}

void MainWindow::toggleLastWindow()
{
    MainWindow *w = lastUsedWindow();
    if (!w)
        openNew(QString())->bringToFront();
    else if (w->isVisible() && !w->isMinimized() && w->isActiveWindow())
        w->hideAway();
    else
        w->bringToFront();
}

QWidget *MainWindow::buildPrivacyNotice(QWidget *parent)
{
    auto *box = new QFrame(parent);
    box->setObjectName("notice");
    auto *row = new QHBoxLayout(box);
    row->setContentsMargins(14, 10, 10, 10);
    row->setSpacing(10);
    auto *text = new QLabel(tr("<b>Some folders are hidden from Trawlr.</b> macOS keeps Desktop, Documents, Downloads and other private "
                               "folders from programs without Full Disk Access. In <b>Privacy &amp; Security → Full Disk Access</b>, "
                               "click <b>+</b>, press <b>⇧⌘G</b>, enter <b>/Applications/Trawlr.app/Contents/MacOS/trawlrd</b> "
                               "and switch it on. They show up here within a minute."),
                            box);
    text->setWordWrap(true);
    text->setTextFormat(Qt::RichText);
    row->addWidget(text, 1);
    auto *open = new QPushButton(tr("Open Settings"), box);
    open->setAutoDefault(false);
    connect(open, &QPushButton::clicked, this, [] { Platform::openFullDiskAccessSettings(); });
    row->addWidget(open, 0, Qt::AlignVCenter);
    auto *close = new QToolButton(box);
    close->setText(QStringLiteral("✕"));
    close->setToolTip(tr("Hide until Trawlr is started again"));
    close->setAutoRaise(true);
    connect(close, &QToolButton::clicked, this, [this] {
        m_noticeDismissed = true;
        m_notice->hide();
    });
    row->addWidget(close, 0, Qt::AlignTop);
    box->hide();
    return box;
}

void MainWindow::updateTrayIcon()
{
    static QPointer<QSystemTrayIcon> tray;
    const bool want = OptionsDialog::showTrayIcon() && QSystemTrayIcon::isSystemTrayAvailable();
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // On Windows and macOS the global hotkeys belong to this program: with a
    // tray icon to come back from, closing the last window keeps it running.
    QApplication::setQuitOnLastWindowClosed(!want);
#endif
    if (!want) {
        delete tray;
        return;
    }
    if (tray)
        return;
    tray = new QSystemTrayIcon(QApplication::windowIcon(), qApp);
    tray->setToolTip(QApplication::applicationDisplayName());
    auto *menu = new QMenu;
    connect(tray, &QObject::destroyed, menu, &QObject::deleteLater);
    menu->addAction(tr("&Show Trawlr"), [] {
        if (MainWindow *w = lastUsedWindow())
            w->bringToFront();
        else
            openNew(QString())->bringToFront();
    });
    menu->addAction(QIcon::fromTheme("window-new"), tr("&New Window"), [] { openNew(QString())->bringToFront(); });
    menu->addAction(QIcon::fromTheme("configure"), tr("&Options…"), [] {
        MainWindow *w = lastUsedWindow();
        if (!w)
            w = openNew(QString());
        w->bringToFront();
        w->showOptions();
    });
    menu->addSeparator();
    menu->addAction(QIcon::fromTheme("application-exit"), tr("E&xit"), [] {
        for (const QPointer<MainWindow> &w : QList<QPointer<MainWindow>>(windows()))
            if (w)
                w->close(); // each saves its settings
        QApplication::quit();
    });
    tray->setContextMenu(menu);
    connect(tray, &QSystemTrayIcon::activated, qApp, [](QSystemTrayIcon::ActivationReason why) {
        if (why == QSystemTrayIcon::Trigger)
            toggleLastWindow();
    });
    tray->show();
}

bool MainWindow::event(QEvent *e)
{
    if (e->type() == QEvent::WindowActivate) {
        auto &list = windows();
        list.removeAll(QPointer<MainWindow>(this));
        list.prepend(this);
    }
    return QMainWindow::event(e);
}

void MainWindow::setSort(const QString &key, bool desc)
{
    m_sortKey = key;
    m_desc = desc;
    for (QAction *a : m_sortGroup->actions())
        a->setChecked(a->data().toString() == key);
    m_sortDesc->setChecked(desc);
    int column = -1;
    for (int i = 0; i < 4; ++i)
        if (key == QLatin1String(kColumnSort[i]))
            column = i;
    m_view->header()->setSortIndicator(column, desc ? Qt::DescendingOrder : Qt::AscendingOrder);
}

void MainWindow::runSearch()
{
    QueryParams p;
    // The user's own filter words (`vid:`) become the built-in ones the
    // service reads. In regex mode the whole box is one pattern.
    const QString text = m_regex->isChecked() ? m_search->text() : FilterAliases::expand(m_search->text());
    const QString filter = m_filterGroup->checkedAction() ? m_filterGroup->checkedAction()->data().toString() : QString();
    p.regex = m_regex->isChecked();
    if (!filter.isEmpty()) {
        // In regex mode the whole box is one pattern, so the filter is added
        // as its own term and the pattern as an explicit `regex:` term.
        if (p.regex && !text.trimmed().isEmpty()) {
            p.text = FilterAliases::filterTerm(filter) + QStringLiteral(" regex:\"") + text + QLatin1Char('"');
            p.regex = false;
        } else {
            p.text = FilterAliases::filterTerm(filter) + QLatin1Char(' ') + text;
        }
    } else {
        p.text = text;
    }
    p.sort = m_sortKey;
    p.desc = m_desc;
    p.matchCase = m_matchCase->isChecked();
    p.matchPath = m_matchPath->isChecked();
    p.wholeWord = m_wholeWord->isChecked();
    p.exclude = OptionsDialog::excludedFolders();
    m_view->setHighlightTerms(highlightTerms(text, m_regex->isChecked()));
    m_store->setQuery(p);
    setWindowTitle(text.trimmed().isEmpty() ? tr("Trawlr") : tr("%1 - Trawlr").arg(text.trimmed()));
}

void MainWindow::updateStatusBar()
{
    const QLocale loc;
    const qint64 selected = m_view->selection().count();
    const qint64 total = m_store->total();
    for (QAction *a : std::as_const(m_selectionActions))
        a->setEnabled(selected > 0);
    if (m_openWith) {
        const QList<Row> rows = selected == 1 ? m_view->loadedSelection(1) : QList<Row>();
        m_openWith->setEnabled(selected == 1 && (rows.isEmpty() || !rows.first().isDir));
    }

    QString text;
    if (!m_refusal.isEmpty()) {
        text = m_refusal;
    } else if (!m_client->isConnected()) {
        text = tr("Not connected to the index service");
    } else if (!m_store->error().isEmpty()) {
        text = m_store->error();
    } else if (selected == 1) {
        const QList<Row> rows = m_view->loadedSelection(1);
        text = rows.isEmpty() ? tr("1 item selected") : rows.first().path();
    } else if (selected > 1) {
        text = tr("%1 of %2 selected").arg(loc.toString(selected), loc.toString(total));
    } else {
        text = total == 1 ? tr("1 item") : tr("%1 items").arg(loc.toString(total));
        // Say so, or the missing results are a mystery later.
        const qsizetype excluded = m_store->params().exclude.size();
        if (excluded > 0)
            text += QStringLiteral("  ·  ") + (searchesExcluded(m_store->params()) ? tr("excluded folders included")
                                               : excluded == 1                    ? tr("1 folder excluded")
                                                                                  : tr("%1 folders excluded").arg(excluded));
    }
    m_countLabel->setText(text);

    const bool searched = m_client->isConnected() && m_refusal.isEmpty() && m_store->error().isEmpty() && m_store->hasResults() && selected == 0;
    const double ms = m_store->lastMs();
    m_timeLabel->setText(!searched ? QString() : ms < 1 ? tr("in under 1 ms") : tr("in %1 ms").arg(loc.toString(qRound(ms))));

    // In place of an empty list, say why it is empty.
    const QString query = m_search->text().trimmed();
    const bool filtered = m_filterGroup->checkedAction() && !m_filterGroup->checkedAction()->data().toString().isEmpty();
    if (!m_refusal.isEmpty()) {
        m_view->setEmptyState(Icons::Warning, tr("No access to the index"), m_refusal);
    } else if (!m_client->isConnected()) {
        m_view->setEmptyState(Icons::Offline, tr("Can't reach the index service"),
                              tr("Searching needs the background service, trawlrd. Start it with\n"
                                 "%1\n"
                                 "and this window connects to it by itself.").arg(Platform::startServiceHint()));
    } else if (!m_store->error().isEmpty()) {
        m_view->setEmptyState(Icons::Warning, tr("That search didn't work"), m_store->error());
    } else if (m_indexState == QLatin1String("starting") || m_indexState == QLatin1String("scanning")) {
        m_view->setEmptyState(Icons::Search, tr("Building the index…"), tr("Results will show up here as soon as the first scan is done."));
    } else if (!query.isEmpty() || filtered) {
        m_view->setEmptyState(Icons::NoResults, query.isEmpty() ? tr("Nothing of this kind") : tr("No results for “%1”").arg(query),
                              tr("Check the spelling, try fewer words, or turn off some of the search switches. Press F1 for the search syntax."));
    } else {
        m_view->setEmptyState(Icons::Search, tr("Nothing indexed yet"), QString());
    }
}

void MainWindow::updateIndexPill()
{
    const QLocale loc;
    if (!m_refusal.isEmpty())
        m_pill->setState(StatusPill::Offline, tr("No access"), m_refusal);
    else if (!m_client->isConnected())
        m_pill->setState(StatusPill::Offline, tr("Offline"), tr("Not connected to the index service (trawlrd).\nIs it running?  %1").arg(Platform::startServiceHint()));
    else if (m_indexState == QLatin1String("scanning"))
        m_pill->setState(StatusPill::Working, tr("Indexing… %1").arg(loc.toString(m_scanned)), tr("Reading every folder for the first time"));
    else if (m_indexState == QLatin1String("checking"))
        m_pill->setState(StatusPill::Working, tr("Checking…"), tr("Comparing the index with the disk"));
    else if (m_indexState == QLatin1String("starting"))
        m_pill->setState(StatusPill::Working, tr("Loading…"), tr("Loading the saved index"));
    else
        m_pill->setState(StatusPill::Live, tr("Live"), tr("The index is up to date and follows changes as they happen.\nClick for details."));
}

void MainWindow::withSelection(int max, std::function<void(const QList<Row> &)> fn)
{
    const QList<qint64> rows = m_view->selection().rows(max);
    if (rows.isEmpty())
        return;
    m_store->collect(rows, [fn](const QList<Row> &r) {
        if (!r.isEmpty())
            fn(r);
    });
}

static bool openWeb(const Row &row)
{
    const QUrl url(row.webUrl);
    return (url.scheme() == "https" || url.scheme() == "http") && !url.host().isEmpty() && QDesktopServices::openUrl(url);
}

static bool isStreamableMedia(const QString &name)
{
    const QString ext = QFileInfo(name).suffix().toLower();
    if (ext.isEmpty())
        return false;
    static const QSet<QString> kMedia = {
        QStringLiteral("mp4"),  QStringLiteral("m4v"),  QStringLiteral("mp4v"), QStringLiteral("mkv"),
        QStringLiteral("webm"), QStringLiteral("mov"),  QStringLiteral("qt"),   QStringLiteral("avi"),
        QStringLiteral("wmv"),  QStringLiteral("flv"),  QStringLiteral("ts"),   QStringLiteral("m2ts"),
        QStringLiteral("mts"),  QStringLiteral("mpg"),  QStringLiteral("mpeg"), QStringLiteral("m2v"),
        QStringLiteral("ogv"),  QStringLiteral("ogm"),  QStringLiteral("3gp"),  QStringLiteral("3g2"),
        QStringLiteral("divx"), QStringLiteral("asf"),  QStringLiteral("vob"),  QStringLiteral("f4v"),
        QStringLiteral("mp3"),  QStringLiteral("m4a"),  QStringLiteral("aac"),  QStringLiteral("flac"),
        QStringLiteral("fla"),  QStringLiteral("ogg"),  QStringLiteral("opus"), QStringLiteral("wav"),
        QStringLiteral("wma"),  QStringLiteral("mka"),
    };
    return kMedia.contains(ext);
}

void MainWindow::openSelected(bool thenHide)
{
    withSelection(50, [this, thenHide](const QList<Row> &rows) {
        if (rows.size() > 8
            && QMessageBox::question(this, tr("Open"), tr("Open %1 items?").arg(rows.size())) != QMessageBox::Yes)
            return;
        const auto before = m_downloads.size();
        bool opened = false;
        QStringList local;
        QList<Row> toStream;
        for (const Row &r : rows) {
            QString path = RemoteCache::offlinePathFor(r);
            // For remote video/audio, prefer Trawlr's local HTTP Range streaming
            // proxy over downloading the whole file or traversing a FUSE/network
            // mount (rclone, WinFsp, sshfs, cloud placeholders). Only use
            // localPath directly when it sits on a real local disk.
            const bool canStream = path.isEmpty() && r.isRemote() && !r.isDir && isStreamableMedia(r.name)
                && m_client->supportsStreaming() && Platform::canOpenStreamUrl(r.name);
            if (path.isEmpty() && (!canStream || (!r.localPath.isEmpty() && !Platform::isNetworkOrFusePath(r.localPath))))
                path = r.openablePath();
            if (path.isEmpty() && r.isDir) {
                if (openWeb(r))
                    opened = true;
                else
                    statusBar()->showMessage(tr("No local folder or web link is available."), 5000);
                continue;
            }
            if (path.isEmpty() && r.isRemote())
                path = RemoteCache::lookup(r);
            if (!path.isEmpty()) {
                local << path;
                continue;
            }
            if (canStream) {
                toStream.append(r);
                continue;
            }
            queueDownload(r, false);
        }
        const bool downloading = m_downloads.size() > before;
        if (downloading) {
            m_downloads.last().thenHide = thenHide;
            if (before == 0)
                startDownload();
        } else if (opened && thenHide) {
            dismissAfterOpening();
        }
        // Local files and streams open asynchronously: hide once when the first
        // item opens, unless a download or web link already handled that.
        auto hide = std::make_shared<bool>(thenHide && !downloading && !opened);
        for (const QString &path : local)
            openLocalPath(path, [this, hide](bool ok) {
                if (ok && *hide) {
                    *hide = false;
                    dismissAfterOpening();
                }
            });
        for (const Row &r : toStream) {
            QPointer<MainWindow> guard(this);
            m_client->requestStream(r, [guard, r, hide](const QString &url, const QString &) {
                if (!guard)
                    return;
                if (!url.isEmpty() && Platform::openStreamUrl(QUrl(url), r.name)) {
                    if (*hide) {
                        *hide = false;
                        guard->dismissAfterOpening();
                    }
                    return;
                }
                // Fallback: local openable copy if available, else download-to-cache.
                const QString fallback = r.openablePath();
                if (!fallback.isEmpty()) {
                    guard->openLocalPath(fallback, [guard, hide](bool ok) {
                        if (guard && ok && *hide) {
                            *hide = false;
                            guard->dismissAfterOpening();
                        }
                    });
                    return;
                }
                const bool idle = guard->m_downloads.isEmpty();
                guard->queueDownload(r, false);
                if (*hide) {
                    *hide = false;
                    guard->m_downloads.last().thenHide = true;
                }
                if (idle && !guard->m_downloads.isEmpty())
                    guard->startDownload();
            });
        }
    });
}

void MainWindow::openLocalPath(const QString &path, std::function<void(bool)> then)
{
    Platform::openLocal(this, path, [this, path, then = std::move(then)](bool ok) {
        if (!ok)
            statusBar()->showMessage(tr("Could not open %1").arg(QDir::toNativeSeparators(path)), 8000);
        if (then)
            then(ok);
    });
}

void MainWindow::openWithSelected()
{
    if (!Platform::hasOpenWith())
        return;
    withSelection(2, [this](const QList<Row> &rows) {
        if (rows.size() != 1 || rows.first().isDir)
            return;
        const Row &r = rows.first();
        QString path = RemoteCache::offlinePathFor(r);
        if (path.isEmpty())
            path = r.openablePath();
        if (path.isEmpty() && r.isRemote())
            path = RemoteCache::lookup(r);
        if (!path.isEmpty()) {
            openWithPath(path);
            return;
        }
        if (r.isRemote()) {
            const bool idle = m_downloads.isEmpty();
            queueDownload(r, false, true);
            if (idle && !m_downloads.isEmpty())
                startDownload();
        }
    });
}

void MainWindow::openWithPath(const QString &path)
{
    Platform::allowForeground();
    Platform::openWith(this, path, [this, path](bool ok) {
        if (!ok)
            statusBar()->showMessage(tr("Could not open %1").arg(QDir::toNativeSeparators(path)), 8000);
    });
}

void MainWindow::queueDownload(const Row &row, bool pin, bool openWith)
{
    for (PendingDownload &pending : m_downloads) {
        if (pending.pin == pin && pending.row.remote == row.remote && pending.row.remotePath == row.remotePath) {
            if (!pin)
                pending.openWith = openWith;
            return;
        }
    }
    m_downloads.append({row, pin, false, openWith});
}

void MainWindow::startDownload()
{
    const Row row = m_downloads.first().row;
    const bool pin = m_downloads.first().pin;
    auto *box = new QFrame(centralWidget());
    m_downloadBanner = box;
    box->setObjectName("downloadBanner");
    auto *layout = new QHBoxLayout(box);
    layout->setContentsMargins(14, 8, 10, 8);
    layout->setSpacing(12);
    auto *icon = new QLabel(box);
    icon->setPixmap(Icons::icon(Icons::Cloud, Icons::Accent).pixmap(22, 22));
    layout->addWidget(icon);
    auto *details = new QVBoxLayout;
    details->setSpacing(5);
    auto *line = new QHBoxLayout;
    auto *name = new QLabel(box);
    name->setTextFormat(Qt::PlainText);
    name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    name->setText((pin ? tr("Saving offline: %1") : tr("Downloading %1")).arg(row.name));
    name->setToolTip(row.path().toHtmlEscaped());
    line->addWidget(name, 1);
    auto *bytes = new QLabel(box);
    bytes->setObjectName("hint");
    line->addWidget(bytes);
    details->addLayout(line);
    auto *bar = new QProgressBar(box);
    bar->setObjectName("downloadProgress");
    bar->setAccessibleName(name->text());
    bar->setTextVisible(false);
    bar->setFixedHeight(6);
    bar->setRange(0, 0);
    details->addWidget(bar);
    layout->addLayout(details, 1);
    auto *retry = new QPushButton(tr("Retry"), box);
    retry->hide();
    layout->addWidget(retry);
    auto *cancel = new QPushButton(tr("Cancel"), box);
    cancel->setObjectName("cancelDownload");
    layout->addWidget(cancel);
    m_downloadArea->addWidget(box);
    auto *download = new RemoteDownloader(box);
    connect(cancel, &QPushButton::clicked, this, [this, download] {
        download->cancel();
        advanceDownload(false);
    });
    connect(retry, &QPushButton::clicked, this, [this] {
        m_downloadBanner->hide();
        m_downloadBanner->deleteLater();
        startDownload();
    });
    connect(download, &RemoteDownloader::progress, box, [bar, bytes](qint64 done, qint64 total) {
        auto size = [](qint64 n) { return QLocale().formattedDataSize(n, 1, QLocale::DataSizeTraditionalFormat); };
        if (total >= 0) {
            bar->setRange(0, 1000);
            bar->setValue(total ? int(1000.0 * done / total) : 1000);
            bytes->setText(tr("%1 / %2").arg(size(done), size(total)));
        } else {
            bytes->setText(size(done));
        }
    });
    connect(download, &RemoteDownloader::failed, box, [=](const QString &error) {
        icon->setPixmap(Icons::icon(Icons::Warning).pixmap(22, 22));
        name->setText(tr("Could not download %1").arg(row.name));
        bar->hide();
        bytes->hide();
        auto *reason = new QLabel(box);
        reason->setObjectName("hint");
        reason->setTextFormat(Qt::PlainText);
        reason->setWordWrap(true);
        reason->setText(error);
        details->addWidget(reason);
        cancel->setText(tr("Dismiss"));
        retry->show();
    });
    connect(download, &RemoteDownloader::finished, this, [this, pin](const QString &path) {
        if (pin)
            return advanceDownload(false);
        RemoteCache::trim(OptionsDialog::remoteCacheLimit(), path);
        // Hide after opening only if this was the last download waiting.
        const bool hide = m_downloads.first().thenHide && m_downloads.size() == 1;
        const bool openWith = m_downloads.first().openWith;
        advanceDownload(false);
        if (openWith) {
            openWithPath(path);
            return;
        }
        openLocalPath(path, [this, hide](bool ok) {
            if (ok && hide)
                dismissAfterOpening();
        });
    });
    download->start(row, pin ? RemoteDownloader::Offline : RemoteDownloader::Temporary);
}

void MainWindow::advanceDownload(bool opened)
{
    const bool thenHide = m_downloads.takeFirst().thenHide;
    m_downloadBanner->hide();
    m_downloadBanner->deleteLater();
    m_downloadBanner = nullptr;
    if (!m_downloads.isEmpty())
        startDownload();
    else if (opened && thenHide)
        dismissAfterOpening();
}

void MainWindow::activate(int column, Qt::KeyboardModifiers mods)
{
    const bool hide = mods & Qt::ShiftModifier;
    if (column == ResultsView::ColPath && OptionsDialog::pathDoubleClickOpensFolder())
        openContainingFolder(hide);
    else
        openSelected(hide);
}

void MainWindow::openAndHide()
{
    // From the search box with nothing chosen yet: the top result.
    if (m_view->selection().isEmpty())
        m_view->selectOnly(0);
    openSelected(true);
}

void MainWindow::dismissAfterOpening()
{
    // A moment's grace: the desktop hands focus to what was opened using this
    // window's launch token, which needs the window still to be there.
    QTimer::singleShot(250, this, [this] {
        if (OptionsDialog::showTrayIcon() && QSystemTrayIcon::isSystemTrayAvailable())
            hideAway();
        else
            showMinimized();
    });
}

void MainWindow::openInTerminal()
{
    withSelection(1, [this](const QList<Row> &rows) {
        const Row &r = rows.first();
        QString error;
        const QString path = r.onDiskPath();
        if (path.isEmpty())
            return;
        const QString parent = r.isRemote() ? QDir::toNativeSeparators(QFileInfo(path).path()) : r.dir;
        if (!Terminal::openIn(r.isDir ? path : parent, &error))
            QMessageBox::warning(this, tr("Open in Terminal"), error);
    });
}

void MainWindow::runInTerminal()
{
    withSelection(1, [this](const QList<Row> &rows) {
        const Row &r = rows.first();
        QString error;
        const QString path = r.onDiskPath();
        if (path.isEmpty())
            return;
        const bool ok = r.isDir ? Terminal::openIn(path, &error) : Terminal::run(path, &error);
        if (!ok)
            QMessageBox::warning(this, tr("Run in Terminal"), error);
    });
}

// Read-only actions can use offline copies. Rename and Trash must always
// act on the original path, never the contents of the offline store.
static QString readablePath(const Row &row, bool *usingOffline = nullptr)
{
    const QString path = row.onDiskPath();
    if (!path.isEmpty())
        return path;
    const QString offline = RemoteCache::offlinePathFor(row);
    if (usingOffline && !offline.isEmpty())
        *usingOffline = true;
    return offline;
}

static QStringList localPaths(const QList<Row> &rows, bool allowOffline)
{
    QStringList paths;
    for (const Row &r : rows) {
        const QString path = allowOffline ? readablePath(r) : r.onDiskPath();
        if (!path.isEmpty())
            paths << path;
    }
    return paths;
}

void MainWindow::openContainingFolder(bool thenHide)
{
    withSelection(20, [this, thenHide](const QList<Row> &rows) {
        QStringList paths;
        QString fallback;
        bool opened = false;
        for (const Row &r : rows) {
            QString path = readablePath(r);
            const QString parent = r.isRemote() ? QDir::toNativeSeparators(QFileInfo(path.isEmpty() ? r.localPath : path).path()) : r.dir;
            if (path.isEmpty() && !r.localPath.isEmpty() && QFileInfo(parent).isDir())
                path = parent;
            if (!path.isEmpty()) {
                if (paths.isEmpty())
                    fallback = parent;
                paths << path;
            } else {
                opened |= openWeb(r);
            }
        }
        if (!paths.isEmpty())
            Platform::showInFileManager(this, paths, fallback);
        if (thenHide && (opened || !paths.isEmpty()))
            dismissAfterOpening();
    });
}

void MainWindow::showProperties()
{
    withSelection(20, [this](const QList<Row> &rows) {
        const QStringList paths = localPaths(rows, true);
        if (!paths.isEmpty())
            Platform::showProperties(this, paths);
    });
}

static QMimeData *mimeFor(const QList<Row> &rows, bool *usingOffline = nullptr)
{
    QList<QUrl> urls;
    QStringList paths;
    for (const Row &r : rows) {
        QString path = readablePath(r, usingOffline);
        if (path.isEmpty() && !r.isDir)
            path = RemoteCache::lookup(r);
        if (!path.isEmpty())
            urls << QUrl::fromLocalFile(path);
        paths << (path.isEmpty() ? r.path() : path);
    }
    auto *mime = new QMimeData;
    if (!urls.isEmpty())
        mime->setUrls(urls);
    mime->setText(paths.join(QLatin1Char('\n')));
    return mime;
}

void MainWindow::copyFiles()
{
    // In the search box, Ctrl+C copies text as usual.
    if (m_search->hasFocus() && m_search->hasSelectedText()) {
        m_search->copy();
        return;
    }
    withSelection(10000, [](const QList<Row> &rows) { QApplication::clipboard()->setMimeData(mimeFor(rows)); });
}

void MainWindow::copyPaths(bool namesOnly)
{
    withSelection(100000, [namesOnly](const QList<Row> &rows) {
        QStringList out;
        for (const Row &r : rows) {
            const QString value = namesOnly ? r.name : readablePath(r);
            out << (value.isEmpty() ? r.path() : value);
        }
        QApplication::clipboard()->setText(out.join(QLatin1Char('\n')));
    });
}

// Whether this device holds a copy of a remote item that can go while the
// server keeps it: Trawlr's own downloads, or a sync client's local data.
// Checking a sync folder or mount can take a network round trip per item,
// so only the first few items of a large selection are looked at there.
static bool hasLocalCopy(const Row &row, bool checkSynced = true)
{
    if (RemoteCache::hasCopy(row))
        return true;
#ifdef Q_OS_WIN
    if (checkSynced) {
        const QString path = row.onDiskPath();
        return !path.isEmpty() && Platform::canFreeUpSyncedSpace(path);
    }
#else
    Q_UNUSED(checkSynced)
#endif
    return false;
}
constexpr int kSyncedChecks = 100;

static bool freeLocalCopy(const Row &row)
{
    bool ok = RemoteCache::freeSpace(row);
    const QString path = row.onDiskPath();
    if (!path.isEmpty() && Platform::canFreeUpSyncedSpace(path))
        ok &= Platform::freeUpSyncedSpace(path);
    return ok;
}

static void moveToTrash(QWidget *parent, const QStringList &paths)
{
    QStringList failed;
    for (const QString &path : paths)
        if (!QFile::moveToTrash(path))
            failed << path;
    if (!failed.isEmpty())
        QMessageBox::warning(parent, MainWindow::tr("Move to Trash"),
                             MainWindow::tr("%1 of %2 items could not be moved to the trash, for example:\n%3").arg(failed.size()).arg(paths.size()).arg(failed.first()));
}

void MainWindow::trashSelected()
{
    // A bare key such as Delete is an editing key in the search box; with a
    // modifier it is still a command there.
    const QKeySequence k = m_trash->shortcut();
    if (m_search->hasFocus() && !k.isEmpty() && k[0].keyboardModifiers() == Qt::NoModifier)
        return;
    withSelection(10000, [this](const QList<Row> &rows) {
        QList<Row> remote;
        QList<Row> local;
        for (const Row &r : rows)
            (r.isRemote() ? remote : local) << r;
        const QStringList paths = localPaths(local, false);
        if (!remote.isEmpty())
            return deleteRemote(remote, paths);
        if (paths.isEmpty())
            return;
        const QString what = paths.size() == 1 ? tr("Move “%1” to the trash?").arg(QFileInfo(paths.first()).fileName()) : tr("Move %1 items to the trash?").arg(paths.size());
        if (QMessageBox::question(this, tr("Move to Trash"), what, QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Yes) != QMessageBox::Yes)
            return;
        moveToTrash(this, paths);
    });
}

// Items from a server: delete them there, or only the copy on this device.
// A remote's local_path is a sync folder or a mount (rclone, WinFsp), and
// deleting there deletes on the server too, so "local" means freeing the
// space (Trawlr's downloads, a sync client's downloaded data) and keeping
// the item on the server.
void MainWindow::deleteRemote(const QList<Row> &rows, const QStringList &localPaths)
{
    QStringList servers;
    bool anyLocalCopy = false, anySynced = false;
    for (int i = 0; i < rows.size(); ++i) {
        const Row &r = rows.at(i);
        if (!servers.contains(r.remote))
            servers << r.remote;
        const bool look = i < kSyncedChecks;
        if (hasLocalCopy(r, look)) {
            anyLocalCopy = true;
        } else if (look && !anySynced) {
            const QString path = r.onDiskPath();
            anySynced = !path.isEmpty() && !Platform::isCloudPlaceholder(path);
        }
    }
    const QString server = servers.size() == 1 ? servers.first() : tr("their servers");
    // From the service's status; a service too old to say counts as Nextcloud.
    bool allNextcloud = true, allReadOnly = true;
    for (const QString &name : std::as_const(servers)) {
        const QJsonObject info = m_remoteInfo.value(name);
        allNextcloud &= info.value("kind").toString(QStringLiteral("nextcloud")) == QLatin1String("nextcloud");
        allReadOnly &= info.value("read_only").toBool();
    }

    QMessageBox box(QMessageBox::Question, tr("Delete"), QString(), QMessageBox::NoButton, this);
    box.setTextFormat(Qt::RichText);
    box.setText(rows.size() == 1 ? tr("Delete “%1” from %2?").arg(rows.first().name.toHtmlEscaped(), server.toHtmlEscaped())
                                 : tr("Delete %1 items from %2?").arg(rows.size()).arg(server.toHtmlEscaped()));
    QStringList info;
    if (allReadOnly) {
        info << tr("Deleting on %1 is turned off in the Trawlr service's settings (<i>read_only</i>).").arg(server.toHtmlEscaped());
    } else {
        info << (rows.size() == 1 ? tr("<b>Delete from %1</b> deletes it on the server and any copy on this device.")
                                  : tr("<b>Delete from %1</b> deletes them on the server and any copies on this device."))
                        .arg(server.toHtmlEscaped())
                    + QLatin1Char(' ')
                    + (allNextcloud ? tr("Nextcloud keeps deleted files under <i>Deleted files</i> for a while, so they can be restored from there.")
                                    : tr("A WebDAV server may delete them for good."));
    }
    if (anyLocalCopy)
        info << (rows.size() == 1 ? tr("<b>Delete Local Copy</b> keeps it on %1 and frees the space it takes on this device.")
                                  : tr("<b>Delete Local Copy</b> keeps them on %1 and frees the space they take on this device."))
                    .arg(server.toHtmlEscaped());
    if (anySynced)
        info << tr("Its local folder is kept in sync with the server, or is a mount of it, so deleting it there would delete it on the server too.");
    if (!localPaths.isEmpty())
        info << tr("The other %1 selected items are only on this device and go to the trash either way.").arg(localPaths.size());
    box.setInformativeText(info.join(QStringLiteral("<br><br>")));
    QPushButton *onServer = allReadOnly ? nullptr : box.addButton(tr("Delete from %1").arg(server), QMessageBox::DestructiveRole);
    QPushButton *here = anyLocalCopy ? box.addButton(tr("Delete Local Copy"), QMessageBox::AcceptRole) : nullptr;
    QPushButton *cancel = box.addButton(QMessageBox::Cancel);
    // Enter never deletes on a server by accident.
    box.setDefaultButton(here ? here : cancel);
    box.setEscapeButton(cancel);
    box.exec();

    if (box.clickedButton() == here && here) {
        bool ok = true;
        for (const Row &r : rows)
            ok &= freeLocalCopy(r);
        moveToTrash(this, localPaths);
        statusBar()->showMessage(ok ? tr("Freed the space on this device; the server keeps its copy.") : tr("Some local copies could not be removed."), 8000);
        return;
    }
    if (!onServer || box.clickedButton() != onServer)
        return;
    moveToTrash(this, localPaths);
    auto *deleter = new RemoteDeleter(this);
    connect(deleter, &RemoteDeleter::progress, this, [this, server](int done, int total) {
        if (done < total)
            statusBar()->showMessage(tr("Deleting from %1… %2 of %3").arg(server).arg(done + 1).arg(total));
    });
    // Trawlr's own copies would only be orphans now.
    connect(deleter, &RemoteDeleter::deleted, this, [](const Row &row) { RemoteCache::freeSpace(row); });
    connect(deleter, &RemoteDeleter::finished, this, [this, deleter, server, total = rows.size()](const QStringList &failures) {
        deleter->deleteLater();
        if (failures.isEmpty()) {
            statusBar()->showMessage(total == 1 ? tr("Deleted from %1.").arg(server) : tr("Deleted %1 items from %2.").arg(total).arg(server), 8000);
            return;
        }
        statusBar()->clearMessage();
        const QString message = tr("%1 of %2 items could not be deleted from %3:\n\n%4")
                                    .arg(failures.size())
                                    .arg(total)
                                    .arg(server, failures.mid(0, 5).join(QLatin1Char('\n')));
        QTimer::singleShot(0, this, [this, message] { QMessageBox::warning(this, tr("Delete"), message); });
    });
    deleter->start(rows);
}

void MainWindow::renameSelected()
{
    m_view->editName();
}

void MainWindow::renameItem(const Row &row, const QString &newName)
{
    Row renamed = row;
    renamed.name = newName;
    const QString from = row.onDiskPath();
    if (from.isEmpty())
        return;
    const QString to = row.isRemote() ? QDir::toNativeSeparators(QFileInfo(from).dir().filePath(newName)) : renamed.path();
    QString error = FileOps::invalidNameReason(newName);
    if (error.isEmpty() && FileOps::rename(from, to, &error)) {
        m_view->noteRenamed(row.path(), renamed.path());
        updateStatusBar();
        return;
    }
    // Straight back to the name to fix it, unless the user has moved on
    // (clicked another row, or out of the list).
    const Row *cur = m_store->cached(m_view->currentRow());
    const bool again = m_view->hasFocus() && cur && cur->path() == row.path() && m_view->selection().count() == 1;
    QMessageBox::warning(this, tr("Rename"), tr("“%1” could not be renamed to “%2”.\n\n%3").arg(row.name, newName, error));
    if (again) {
        m_view->setFocus();
        m_view->editName(newName);
    }
}

void MainWindow::startDrag()
{
    const QList<Row> rows = m_view->loadedSelection(2000);
    if (rows.isEmpty())
        return;
    auto *drag = new QDrag(m_view);
    bool usingOffline = false;
    drag->setMimeData(mimeFor(rows, &usingOffline));
    Qt::DropActions actions = Qt::CopyAction | Qt::LinkAction;
    if (!usingOffline)
        actions |= Qt::MoveAction;
    drag->exec(actions, Qt::CopyAction);
}

void MainWindow::showContextMenu(const QPoint &globalPos)
{
    const QList<QStringList> groups = {
        {"file.open", "file.openWith", "file.openFolder", "file.openTerminal", "file.runTerminal"},
        {"file.copy", "file.copyPath", "file.copyName"},
        {"file.rename", "file.trash", "file.properties"},
    };
    QMenu menu(this);
    const auto selection = m_view->loadedSelection(10000);
    const Row item = selection.value(0);
    const bool singleFile = m_view->selection().count() == 1 && !selection.isEmpty() && !item.isDir;
    const bool remoteOnly = item.isRemote() && m_view->selection().count() == 1 && item.onDiskPath().isEmpty();
    bool canPin = false, canFree = false;
    int looked = 0;
    for (const Row &row : selection) {
        if (!row.isRemote())
            continue;
        if (row.isDir) {
            canFree = canFree || RemoteCache::hasPinnedUnder(row);
        } else {
            const bool pinned = RemoteCache::isPinned(row);
            canPin |= !pinned;
            canFree = canFree || pinned || QFileInfo(RemoteCache::pathFor(row)).isFile();
        }
        canFree = canFree || hasLocalCopy(row, looked++ < kSyncedChecks);
        if (canPin && canFree)
            break;
    }
    for (const QStringList &group : groups) {
        if (!menu.isEmpty())
            menu.addSeparator();
        for (const QString &id : group) {
            if (id == "file.openWith" && !singleFile)
                continue;
            if (remoteOnly && (id == "file.rename" || (id == "file.properties" && !RemoteCache::isPinned(item))
                               || id == "file.openTerminal" || id == "file.runTerminal"))
                continue;
            for (const Command &c : std::as_const(m_commands))
                if (c.id == id)
                    menu.addAction(c.action);
            if (item.isRemote() && !item.webUrl.isEmpty()) {
                if (id == "file.openFolder")
                    menu.addAction(Icons::icon(Icons::Cloud), tr("Open in Browser"), this, [item] { openWeb(item); });
                if (id == "file.copyPath")
                    menu.addAction(tr("Copy Web Link"), this, [item] { QApplication::clipboard()->setText(item.webUrl); });
            }
        }
    }
    if (canPin || canFree)
        menu.addSeparator();
    if (canPin) {
        menu.addAction(Icons::icon(Icons::CloudPinned), tr("Always Keep on This Device"), this, [this] {
            withSelection(10000, [this](const QList<Row> &rows) {
                const bool idle = m_downloads.isEmpty();
                for (const Row &row : rows)
                    if (row.isRemote() && !row.isDir && !RemoteCache::isPinned(row))
                        queueDownload(row, true);
                if (idle && !m_downloads.isEmpty())
                    startDownload();
            });
        });
    }
    if (canFree) {
        menu.addAction(Icons::icon(Icons::Cloud), tr("Free Up Space"), this, [this] {
            withSelection(10000, [this](const QList<Row> &rows) {
                bool ok = true;
                for (const Row &row : rows)
                    if (row.isRemote())
                        ok &= freeLocalCopy(row);
                if (!ok)
                    statusBar()->showMessage(tr("Some local copies could not be removed."), 5000);
            });
        });
    }
    addExcludeMenu(&menu);
    // Items from a server get a choice of where to delete them.
    const QString trashText = m_trash->text();
    const QIcon trashIcon = m_trash->icon();
    if (std::any_of(selection.cbegin(), selection.cend(), [](const Row &r) { return r.isRemote(); })) {
        m_trash->setText(tr("&Delete…"));
        m_trash->setIcon(QIcon::fromTheme("edit-delete"));
    }
    menu.exec(globalPos);
    m_trash->setText(trashText);
    m_trash->setIcon(trashIcon);
}

// The folders a result is in, innermost first, down to (not including) the
// top of a drive or "/": the choices for leaving it out of the results.
static QStringList foldersAround(const Row &r)
{
    const QChar sep = Platform::separator();
    QStringList out;
    QString d = r.isDir ? r.path() : r.dir;
    while (!d.isEmpty() && !d.endsWith(sep) && out.size() < 12) {
        out << d;
        const QString up = d.left(qMax(0, int(d.lastIndexOf(sep))));
        if (up.isEmpty() || up.endsWith(QLatin1Char(':')))
            break;
        d = up;
    }
    return out;
}

void MainWindow::addExcludeMenu(QMenu *menu)
{
    const QList<Row> rows = m_view->loadedSelection(1);
    const QStringList folders = rows.isEmpty() ? QStringList() : foldersAround(rows.first());
    const QStringList excluded = OptionsDialog::excludedFolders();
    if (folders.isEmpty() && excluded.isEmpty())
        return;
    menu->addSeparator();
    QMenu *sub = menu->addMenu(tr("E&xclude from Results"));
    for (const QString &f : folders) {
        QString label = f;
        QAction *a = sub->addAction(label.replace(QLatin1Char('&'), QLatin1String("&&")));
        connect(a, &QAction::triggered, this, [f] {
            OptionsDialog::setExcludedFolders(OptionsDialog::excludedFolders() << f);
            applySettingsToAll(false);
        });
    }
    if (!folders.isEmpty())
        sub->addSeparator();
    QAction *manage = sub->addAction(tr("&Manage Excluded Folders…"));
    connect(manage, &QAction::triggered, this, [this] { showOptions(tr("Search")); });
}

void MainWindow::showSyntaxHelp()
{
    struct Example {
        const char *code;
        QString what;
    };
    const QList<QPair<QString, QList<Example>>> sections = {
        {tr("Words"),
         {{"report 2024", tr("Names containing both words")},
          {"jpg|png", tr("Either word")},
          {"!tmp", tr("Leave out names containing the word")},
          {"\"annual report\"", tr("An exact phrase, spaces included")},
          {"<jpg|png> holiday", tr("Grouping")},
          {"*.pdf", tr("Wildcards * and ?; they must match the whole name")},
          {"docs/ report", tr("A term with a slash is matched against the full path")}}},
        {tr("Filters"),
         {{"ext:jpg;png", tr("By extension")},
          {"size:>10mb", tr("By size. Also size:1mb..2gb, and empty, tiny, small, medium, large, huge, gigantic")},
          {"dm:today", tr("By date modified. Also yesterday, thisweek, lastmonth, last2weeks, 2024-03, >2023, a..b")},
          {"folder:", tr("Only folders (file: for only files)")},
          {"pic:", tr("By kind, anywhere in the search: audio: video: pic: doc: zip: exe: (right-click a filter chip to change its word or extensions)")},
          {"parent:/etc", tr("Directly inside that folder")},
          {"excluded: report", tr("Look in the folders excluded from results too")},
          {"empty:", tr("Empty folders")}}},
        {tr("For one term"),
         {{"case:README", tr("Match case")},
          {"path:src", tr("Match against the full path")},
          {"regex:^IMG_\\d+", tr("A regular expression")},
          {"ww:test", tr("Whole words only")},
          {"wfn:Makefile", tr("The whole file name")},
          {"startwith:IMG_", tr("Name starts with the text (endwith: for the end)")}}},
    };

    QDialog dlg(this);
    dlg.setWindowTitle(tr("Search Syntax"));
    dlg.resize(640, 660);
    auto *outer = new QVBoxLayout(&dlg);
    outer->setContentsMargins(22, 20, 22, 16);
    outer->setSpacing(4);
    auto *title = new QLabel(tr("Search syntax"), &dlg);
    QFont tf = title->font();
    tf.setPointSizeF(tf.pointSizeF() * 1.45);
    tf.setWeight(QFont::DemiBold);
    title->setFont(tf);
    outer->addWidget(title);
    auto *sub = new QLabel(tr("Combine any of these. Click an example to try it."), &dlg);
    sub->setObjectName("hint");
    outer->addWidget(sub);
    outer->addSpacing(10);

    auto *scroll = new QScrollArea(&dlg);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *body = new QWidget;
    body->setObjectName("syntaxBody");
    auto *grid = new QGridLayout(body);
    grid->setContentsMargins(0, 0, 8, 0);
    grid->setHorizontalSpacing(16);
    grid->setVerticalSpacing(7);
    grid->setColumnStretch(1, 1);
    int row = 0;
    for (const auto &section : sections) {
        auto *head = new QLabel(section.first.toUpper(), body);
        head->setObjectName("sectionTitle");
        grid->addWidget(head, row++, 0, 1, 2);
        for (const Example &ex : section.second) {
            const QString code = QString::fromUtf8(ex.code);
            auto *b = new QPushButton(code, body);
            b->setObjectName("example");
            b->setCursor(Qt::PointingHandCursor);
            b->setAutoDefault(false);
            b->setToolTip(tr("Search for %1").arg(code));
            connect(b, &QPushButton::clicked, &dlg, [this, &dlg, code] {
                m_search->setText(code);
                dlg.accept();
            });
            auto *what = new QLabel(ex.what, body);
            what->setWordWrap(true);
            what->setObjectName("hint");
            grid->addWidget(b, row, 0, Qt::AlignLeft | Qt::AlignVCenter);
            grid->addWidget(what, row, 1);
            ++row;
        }
        grid->setRowMinimumHeight(row++, 14);
    }
    grid->setRowStretch(row, 1);
    scroll->setWidget(body);
    outer->addWidget(scroll, 1);
    auto *close = new QPushButton(tr("Close"), &dlg);
    close->setDefault(true);
    connect(close, &QPushButton::clicked, &dlg, &QDialog::accept);
    auto *buttons = new QHBoxLayout;
    buttons->addStretch(1);
    buttons->addWidget(close);
    outer->addSpacing(8);
    outer->addLayout(buttons);
    dlg.exec();
    m_search->setFocus();
}

void MainWindow::showIndexStatus(const QJsonObject &s)
{
    const QLocale loc;
    QString html = tr("<p><b>%1</b> files and <b>%2</b> folders indexed, using %3 MB of memory.</p>")
                       .arg(loc.toString(qint64(s.value("files").toDouble())), loc.toString(qint64(s.value("folders").toDouble())))
                       .arg(qint64(s.value("memory_mb").toDouble()));
    html += QStringLiteral("<table cellspacing='4'>");
    for (const QJsonValue &v : s.value("filesystems").toArray()) {
        const QJsonObject f = v.toObject();
        const QString watch = f.value("watch").toString();
        const QString how = watch == QLatin1String("filesystem") ? tr("live, whole filesystem")
                            : watch == QLatin1String("per-folder") ? tr("live, folder by folder") : tr("not watched");
        html += QStringLiteral("<tr><td><b>%1</b></td><td>%2</td><td>%3</td></tr>").arg(f.value("mount").toString().toHtmlEscaped(), f.value("type").toString(), how);
    }
    html += QStringLiteral("</table>");
    const QJsonArray remotes = s.value("remotes").toArray();
    if (!remotes.isEmpty())
        html += tr("<h3>Remote sources</h3>");
    for (const auto &value : remotes) {
        const QJsonObject remote = value.toObject();
        const qint64 sync = remote.value("last_sync").toInteger();
        const QString when = sync > 0 ? loc.toString(QDateTime::fromSecsSinceEpoch(sync), QLocale::ShortFormat) : tr("Never");
        html += tr("<p><b>%1</b> · %2<br>%3<br>%4 files and %5 folders · Last sync: %6")
                    .arg(remote.value("name").toString().toHtmlEscaped(), remote.value("state").toString().toHtmlEscaped(),
                         remote.value("url").toString().toHtmlEscaped(), loc.toString(remote.value("files").toInteger()),
                         loc.toString(remote.value("folders").toInteger()), when.toHtmlEscaped());
        const QString error = remote.value("error").toString();
        if (!error.isEmpty())
            html += QStringLiteral("<br>") + error.toHtmlEscaped();
        html += QStringLiteral("</p>");
    }
    html += tr("<p>%1 change events handled since the service started.</p>").arg(loc.toString(qint64(s.value("events").toDouble())));
    const qint64 unwatched = qint64(s.value("unwatched_folders").toDouble());
    if (unwatched > 0)
        html += tr("<p><b>%1 folders are not being watched</b> because the per-user limit on folder watches was reached. "
                   "Install trawlrd as a system service to watch whole filesystems instead.</p>").arg(loc.toString(unwatched));
    html += tr("<p>Service: trawlrd %1, %2 mode, %3.<br>Socket: %4</p>")
                .arg(s.value("version").toString(), s.value("mode").toString(), s.value("state").toString(), m_client->socketPath().toHtmlEscaped());
    QMessageBox box(this);
    box.setWindowTitle(tr("Index Status"));
    box.setTextFormat(Qt::RichText);
    box.setText(html);
    box.exec();
}

bool MainWindow::eventFilter(QObject *o, QEvent *e)
{
    if (o == m_search && e->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(e);
        switch (ke->key()) {
        case Qt::Key_Down:
        case Qt::Key_Up:
        case Qt::Key_PageDown:
        case Qt::Key_PageUp:
            // Arrow keys in the search box drive the list.
            m_view->setFocus();
            QApplication::sendEvent(m_view, e);
            return true;
        case Qt::Key_Return:
        case Qt::Key_Enter:
            if (ke->modifiers() & (Qt::ControlModifier | Qt::AltModifier))
                break;
            if (m_view->selection().isEmpty())
                m_view->selectOnly(0);
            else
                openSelected();
            m_view->setFocus();
            return true;
        case Qt::Key_Escape:
            if (m_search->text().isEmpty())
                close();
            else
                m_search->clear();
            return true;
        case Qt::Key_A:
            if (ke->modifiers() == Qt::ControlModifier && m_search->text().isEmpty()) {
                m_view->selectAll();
                return true;
            }
            break;
        default:
            break;
        }
    }
    if (o == m_view && e->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(e);
        if (ke->key() == Qt::Key_A && ke->modifiers() == Qt::ControlModifier) {
            m_view->selectAll();
            return true;
        }
        if (ke->key() == Qt::Key_Escape) {
            m_search->setFocus();
            m_search->selectAll();
            return true;
        }
    }
    return QMainWindow::eventFilter(o, e);
}

void MainWindow::applyTheme(const QString &key)
{
    QSettings().setValue("view/theme", key == QLatin1String("light") || key == QLatin1String("dark") ? key : QStringLiteral("system"));
    Theme::ensure();
    Theme::apply();
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    QSettings s;
    s.setValue("window/geometry", saveGeometry());
    s.setValue("view/columns", m_view->header()->saveState());
    s.setValue("view/sort", m_sortKey);
    s.setValue("view/descending", m_desc);
    s.setValue("search/matchCase", m_matchCase->isChecked());
    s.setValue("search/wholeWord", m_wholeWord->isChecked());
    s.setValue("search/matchPath", m_matchPath->isChecked());
    s.setValue("search/regex", m_regex->isChecked());
    QMainWindow::closeEvent(e);
    // Once it is gone: no window left may mean no Dock icon (macOS).
    QTimer::singleShot(0, qApp, &MainWindow::updateDockIcon);
}
