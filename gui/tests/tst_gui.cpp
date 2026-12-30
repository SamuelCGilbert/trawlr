// End-to-end test of the window: starts trawlrd on a scratch folder,
// then types, navigates, sorts and changes files on disk, checking what the
// window shows. Run with QT_QPA_PLATFORM=offscreen; set TRAWLRD_BIN to
// the daemon binary (default ../../../target/release/trawlrd).
#include "fileops.h"
#include "hoverpreview.h"
#include "instance.h"
#include "mainwindow.h"
#include "optionsdialog.h"
#include "resultstore.h"
#include "remotedownload.h"
#include "resultsview.h"
#include "shortcuts.h"
#include "terminal.h"
#include "thumbnails.h"

#include <QAction>
#include <QBuffer>
#include <QCheckBox>
#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeySequenceEdit>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocalServer>
#include <QMenu>
#include <QProgressBar>
#include <QSpinBox>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QtTest>
#include <atomic>
#include <thread>

// Stands in for the desktop when the window opens a file:// URL.
class UrlCatcher : public QObject {
    Q_OBJECT
public:
    QList<QUrl> urls;
public slots:
    void open(const QUrl &u) { urls << u; }
};

// The normal query connection stays open while downloads use fresh sockets.
class RemoteServer : public QLocalServer {
public:
    UrlCatcher catcher;
    QByteArray oldSocket = qgetenv("TRAWLRD_SOCKET");
    QByteArray payload = QByteArray("ab\0cd\nef", 8);
    QJsonObject row{{"remote", "Nextcloud"}, {"rpath", "Videos/clip.mp4"}, {"p", QDir::toNativeSeparators("Nextcloud:/Videos")},
                    {"n", "clip.mp4"}, {"s", payload.size()}, {"m", 1735234020}, {"web", "https://example.org/files?dir=/Videos&scrollto=clip.mp4"}};
    QJsonArray extraRows;
    QList<QJsonObject> downloads;
    QList<QJsonObject> streams;
    QList<QJsonObject> thumbnails;
    QList<QJsonObject> deletes;
    QByteArray thumbnailPng;
    // What the next "delete" replies; empty means it worked.
    QJsonObject deleteReply;
    // Sent in reply to "status" when not empty.
    QJsonArray statusRemotes;
    bool advertiseStream = false;
    QString streamUrl = QStringLiteral("http://127.0.0.1:43210/abcdef0123456789/clip.mp4");
    bool streamFails = false;
    std::function<void(QLocalSocket *)> reply = [this](QLocalSocket *socket) {
        // A single write deliberately coalesces the header with binary content.
        socket->write("{\"ok\":true,\"size\":8,\"mtime\":1735234020}\n" + payload);
        socket->disconnectFromServer();
    };

    RemoteServer()
    {
        QDesktopServices::setUrlHandler("file", &catcher, "open");
        QDesktopServices::setUrlHandler("https", &catcher, "open");
        connect(this, &QLocalServer::newConnection, this, [this] {
            auto *socket = nextPendingConnection();
            connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
                while (socket->canReadLine()) {
                    const auto op = QJsonDocument::fromJson(socket->readLine()).object();
                    if (op["op"] == "download") {
                        downloads.append(op);
                        reply(socket);
                        return;
                    }
                    if (op["op"] == "stream") {
                        streams.append(op);
                        const QJsonObject res = streamFails
                            ? QJsonObject{{"ok", false}, {"qid", op["qid"]}, {"error", "stream unavailable"}}
                            : QJsonObject{{"ok", true}, {"qid", op["qid"]}, {"url", streamUrl}, {"size", payload.size()}, {"mtime", 1735234020}};
                        socket->write(QJsonDocument(res).toJson(QJsonDocument::Compact) + '\n');
                        continue;
                    }
                    if (op["op"] == "thumbnail") {
                        thumbnails.append(op);
                        const QJsonObject res = thumbnailPng.isEmpty()
                            ? QJsonObject{{"ok", false}, {"qid", op["qid"]}, {"error", "no preview"}}
                            : QJsonObject{{"ok", true}, {"qid", op["qid"]}, {"mime", "image/png"}, {"data", QString::fromLatin1(thumbnailPng.toBase64())}};
                        socket->write(QJsonDocument(res).toJson(QJsonDocument::Compact) + '\n');
                        continue;
                    }
                    if (op["op"] == "delete") {
                        deletes.append(op);
                        QJsonObject res = deleteReply.isEmpty() ? QJsonObject{{"ok", true}, {"qid", op["qid"]}} : deleteReply;
                        socket->write(QJsonDocument(res).toJson(QJsonDocument::Compact) + '\n');
                        continue;
                    }
                    if (op["op"] == "status" && !statusRemotes.isEmpty()) {
                        const QJsonObject res{{"state", "ready"}, {"files", 1}, {"remotes", statusRemotes}};
                        socket->write(QJsonDocument(res).toJson(QJsonDocument::Compact) + '\n');
                        continue;
                    }
                    if (op["op"] == "query") {
                        QJsonArray rows = extraRows;
                        rows.prepend(row);
                        QJsonObject result{{"qid", op["qid"]}, {"total", rows.size()}, {"state", "ready"}, {"rows", rows}};
                        if (advertiseStream)
                            result.insert("stream", true);
                        socket->write(QJsonDocument(result).toJson(QJsonDocument::Compact) + '\n');
                    }
                }
            });
        });
    }

    bool start()
    {
        const QString name = "trawlr-test-" + QUuid::createUuid().toString(QUuid::Id128);
        qputenv("TRAWLRD_SOCKET", name.toLocal8Bit());
        return listen(name);
    }

    ~RemoteServer() override
    {
        QDesktopServices::unsetUrlHandler("https");
        QDesktopServices::unsetUrlHandler("file");
        qputenv("TRAWLRD_SOCKET", oldSocket);
    }
};

class GuiTest : public QObject {
    Q_OBJECT
#ifdef Q_OS_UNIX
    // A short path (macOS's own temporary folder is long), written the way
    // the daemon writes it (/tmp is a link to /private/tmp on macOS).
    QTemporaryDir m_dir{QDir(QStringLiteral("/tmp")).canonicalPath() + QStringLiteral("/tst_gui-XXXXXX")};
#else
    QTemporaryDir m_dir;
#endif
    QProcess m_daemon;
    MainWindow *m_win = nullptr;
    QLineEdit *m_search = nullptr;
    ResultsView *m_view = nullptr;
    ResultStore *m_store = nullptr;

    QString tree() const { return m_dir.path() + "/tree"; }
    void write(const QString &rel, int bytes)
    {
        QFile f(tree() + "/" + rel);
        QDir().mkpath(QFileInfo(f).path());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(bytes, 'x'));
    }
    QString status() const { return m_win->statusBar()->findChildren<QLabel *>().first()->text(); }
    QString nameAt(qint64 r) const { const Row *row = m_store->cached(r); return row ? row->name : QStringLiteral("<not loaded>"); }
    QAction *action(const QString &text) const
    {
        for (QAction *a : m_win->findChildren<QAction *>())
            if (a->text().remove('&') == text)
                return a;
        return nullptr;
    }

    static QStringList contextActions(ResultsView *view, const QString &trigger = {})
    {
        QStringList actions;
        QTimer timer;
        QObject::connect(&timer, &QTimer::timeout, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            timer.stop();
            for (QAction *a : menu->actions()) {
                const QString text = a->text().remove('&');
                actions << text;
                if (text == trigger && a->isEnabled() && !trigger.isEmpty())
                    a->trigger();
            }
            menu->close();
        });
        timer.start(10);
        emit view->contextMenuRequested(view->mapToGlobal(QPoint(20, 20)));
        return actions;
    }

    static int windowCount()
    {
        int n = 0;
        for (QWidget *w : QApplication::topLevelWidgets())
            if (qobject_cast<MainWindow *>(w) && w->isVisible())
                ++n;
        return n;
    }
    // Answer the next question box with Yes.
    static void answerYes()
    {
        auto *t = new QTimer;
        QObject::connect(t, &QTimer::timeout, [t] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                box->button(QMessageBox::Yes)->click();
                t->deleteLater();
            }
        });
        t->start(10);
    }
    // Click the button called `button` in the next message box, after
    // noting the texts of all its buttons in `seen`.
    static void answerWith(const QString &button, QStringList *seen)
    {
        auto *t = new QTimer;
        QObject::connect(t, &QTimer::timeout, [t, button, seen] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            t->deleteLater();
            seen->clear();
            QAbstractButton *target = nullptr;
            for (QAbstractButton *b : box->buttons()) {
                *seen << b->text().remove('&');
                if (b->text().remove('&') == button)
                    target = b;
            }
            if (box->defaultButton())
                *seen << "default=" + box->defaultButton()->text().remove('&');
            *seen << box->text() + "\n" + box->informativeText();
            (target ? target : box->escapeButton())->click();
        });
        t->start(10);
    }
    static void closeExtraWindows(QWidget *keep)
    {
        for (QWidget *w : QApplication::topLevelWidgets())
            if (w != keep && qobject_cast<MainWindow *>(w) && w->isVisible())
                w->close();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        qputenv("TRAWLR_CACHE_DIR", m_dir.filePath("cache").toLocal8Bit());
        qputenv("TRAWLR_OFFLINE_DIR", m_dir.filePath("offline").toLocal8Bit());
        QSettings().clear();
    }

    void init()
    {
        // The remote tests exercise the window without a trawlrd binary.
        if (QByteArray(QTest::currentTestFunction()).startsWith("remote")) {
            RemoteCache::clear();
            QVERIFY(RemoteCache::clearAllOffline());
            return;
        }
        if (m_win)
            return;
        write("docs/alpha report.pdf", 3000);
        write("docs/beta.txt", 10);
        write("src/Alpha.rs", 500);
        write("src/gamma.rs", 20);
        write("music/song.mp3", 9000);
        QDir().mkpath(m_dir.path() + "/run");
        const QString sock = m_dir.path() + "/run/s";
        qputenv("TRAWLRD_SOCKET", sock.toLocal8Bit());
        QString bin = qEnvironmentVariable("TRAWLRD_BIN", QCoreApplication::applicationDirPath() + "/../../../target/release/trawlrd");
        m_daemon.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        m_daemon.start(bin, {"--root", tree(), "--socket", sock, "--db", m_dir.path() + "/run/index.db"});
        QVERIFY2(m_daemon.waitForStarted(), qPrintable("cannot start " + bin));
        QTRY_VERIFY(QFile::exists(sock));

        m_win = new MainWindow(QString());
        m_win->resize(1000, 600);
        m_win->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_win));
        m_search = m_win->findChild<QLineEdit *>();
        m_view = m_win->findChild<ResultsView *>();
        m_store = m_win->findChild<ResultStore *>();
        QVERIFY(m_search && m_view && m_store);
        // Match Path is on unless turned off. Off here, so the temporary
        // folder's random name cannot match the test searches.
        QVERIFY(action("Match Path")->isChecked());
        action("Match Path")->trigger();
        // 5 files + 3 folders
        QTRY_COMPARE_WITH_TIMEOUT(status(), QStringLiteral("8 items"), 10000);
    }

    void searchAsYouType()
    {
        QTest::keyClicks(m_search, "alpha");
        QTRY_COMPARE(status(), QStringLiteral("2 items"));
        QCOMPARE(nameAt(0), QStringLiteral("alpha report.pdf"));
        QCOMPARE(nameAt(1), QStringLiteral("Alpha.rs"));
        QCOMPARE(m_win->windowTitle(), QStringLiteral("alpha - Trawlr"));
    }

    void keyboardNavigationAndSelection()
    {
        QTest::keyClick(m_search, Qt::Key_Down);
        QVERIFY(m_view->hasFocus());
        QCOMPARE(m_view->selection().count(), 1);
        QCOMPARE(m_view->currentRow(), 0);
        QCOMPARE(status(), tree() + "/docs/alpha report.pdf");
        QTest::keyClick(m_view, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(m_view->selection().count(), 2);
        QCOMPARE(status(), QStringLiteral("2 of 2 selected"));
        QTest::keyClick(m_view, Qt::Key_Up);
        QCOMPARE(m_view->selection().count(), 1);
        QCOMPARE(m_view->currentRow(), 0);
    }

    void copyFullPath()
    {
        QApplication::clipboard()->clear();
        QTest::keyClick(m_view, Qt::Key_C, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(QApplication::clipboard()->text(), tree() + "/docs/alpha report.pdf");
        QTest::keyClick(m_view, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(QApplication::clipboard()->mimeData()->urls().value(0), QUrl::fromLocalFile(tree() + "/docs/alpha report.pdf"));
    }

    void typingInTheListContinuesTheSearch()
    {
        QTest::keyClicks(m_view, " rs");
        QVERIFY(m_search->hasFocus());
        QCOMPARE(m_search->text(), QStringLiteral("alpha rs"));
        QTRY_COMPARE(status(), QStringLiteral("1 item"));
        QCOMPARE(nameAt(0), QStringLiteral("Alpha.rs"));
    }

    void escapeClearsThenFocuses()
    {
        QTest::keyClick(m_search, Qt::Key_Escape);
        QCOMPARE(m_search->text(), QString());
        QTRY_COMPARE(status(), QStringLiteral("8 items"));
    }

    void sortByClickingAHeader()
    {
        QHeaderView *h = m_view->header();
        const int x = h->sectionViewportPosition(ResultsView::ColSize) + 10;
        QTest::mouseClick(h->viewport(), Qt::LeftButton, {}, QPoint(x, h->height() / 2));
        // Size sorts largest first on the first click.
        QTRY_COMPARE(nameAt(0), QStringLiteral("song.mp3"));
        QCOMPARE(nameAt(1), QStringLiteral("alpha report.pdf"));
        QCOMPARE(h->sortIndicatorSection(), int(ResultsView::ColSize));
        QCOMPARE(h->sortIndicatorOrder(), Qt::DescendingOrder);
        QTest::mouseClick(h->viewport(), Qt::LeftButton, {}, QPoint(x, h->height() / 2));
        QTRY_COMPARE(h->sortIndicatorOrder(), Qt::AscendingOrder);
        QTRY_COMPARE(nameAt(7), QStringLiteral("song.mp3"));
        QTest::mouseClick(h->viewport(), Qt::LeftButton, {}, QPoint(h->sectionViewportPosition(ResultsView::ColName) + 10, h->height() / 2));
        QTRY_COMPARE(nameAt(0), QStringLiteral("alpha report.pdf"));
    }

    void columnsFitTheirContents()
    {
        QHeaderView *h = m_view->header();
        const int vw = m_view->viewport()->width();
        // On by default: everything fits the window, Name takes the slack.
        QVERIFY(m_view->autoFitColumns());
        QTRY_COMPARE(h->length(), vw);
        const int path = h->sectionSize(ResultsView::ColPath);
        QVERIFY2(path > m_view->fontMetrics().horizontalAdvance(tree()) && path < vw / 2, qPrintable(QString::number(path)));
        QVERIFY(h->sectionSize(ResultsView::ColSize) < 140);
        QVERIFY(h->sectionSize(ResultsView::ColName) >= vw - path - h->sectionSize(ResultsView::ColSize) - h->sectionSize(ResultsView::ColDate));
        // A wider window goes to Name alone.
        const int nameBefore = h->sectionSize(ResultsView::ColName);
        m_win->resize(m_win->width() + 200, m_win->height());
        QTRY_COMPARE(h->sectionSize(ResultsView::ColName), nameBefore + 200);
        QCOMPARE(h->sectionSize(ResultsView::ColPath), path);
        m_win->resize(m_win->width() - 200, m_win->height());
        QTRY_COMPARE(h->sectionSize(ResultsView::ColName), nameBefore);

        // Off: Path stretches, and double-clicking a column's edge fits it.
        QAction *fit = action("Fit Columns to Contents");
        QVERIFY(fit && fit->isChecked());
        fit->trigger();
        QVERIFY(!m_view->autoFitColumns());
        QCOMPARE(h->sectionResizeMode(ResultsView::ColPath), QHeaderView::Stretch);
        h->resizeSection(ResultsView::ColName, 60);
        const int edge = h->sectionViewportPosition(ResultsView::ColName) + h->sectionSize(ResultsView::ColName) - 1;
        QTest::mouseDClick(h->viewport(), Qt::LeftButton, {}, QPoint(edge, h->height() / 2));
        const int want = m_view->fontMetrics().horizontalAdvance("alpha report.pdf") + 24;
        QTRY_VERIFY2(h->sectionSize(ResultsView::ColName) >= want && h->sectionSize(ResultsView::ColName) < want + 60,
                     qPrintable(QString::number(h->sectionSize(ResultsView::ColName))));
        fit->trigger();
        QVERIFY(m_view->autoFitColumns());
        QTRY_COMPARE(h->length(), vw);
    }

    void mouseSelection()
    {
        const int rh = m_view->rowHeight();
        QTest::mouseClick(m_view->viewport(), Qt::LeftButton, {}, QPoint(60, rh * 2 + rh / 2));
        QCOMPARE(m_view->selection().rows(10), QList<qint64>{2});
        QTest::mouseClick(m_view->viewport(), Qt::LeftButton, Qt::ControlModifier, QPoint(60, rh * 4 + rh / 2));
        QCOMPARE(m_view->selection().rows(10), (QList<qint64>{2, 4}));
        QTest::mouseClick(m_view->viewport(), Qt::LeftButton, Qt::ShiftModifier, QPoint(60, rh * 6 + rh / 2));
        QCOMPARE(m_view->selection().rows(10), (QList<qint64>{4, 5, 6}));
        // Clicking below the last row clears the selection.
        QTest::mouseClick(m_view->viewport(), Qt::LeftButton, {}, QPoint(60, rh * 12));
        QVERIFY(m_view->selection().isEmpty());
    }

    void liveUpdatesKeepTheSelection()
    {
        m_search->setText("rs");
        QTRY_COMPARE(status(), QStringLiteral("2 items"));
        QTest::keyClick(m_search, Qt::Key_Down);
        QTest::keyClick(m_view, Qt::Key_Down);
        QCOMPARE(nameAt(m_view->currentRow()), QStringLiteral("gamma.rs"));

        // A file that sorts before the selected one appears on disk.
        write("src/delta.rs", 5);
        QTRY_COMPARE(m_store->total(), 3);
        QTRY_COMPARE(nameAt(1), QStringLiteral("delta.rs"));
        // The same file is still selected, though it moved down a row.
        QTRY_COMPARE(m_view->selection().rows(10), QList<qint64>{2});
        QCOMPARE(nameAt(2), QStringLiteral("gamma.rs"));

        QVERIFY(QFile::rename(tree() + "/src/delta.rs", tree() + "/src/renamed.rs"));
        QTRY_COMPARE(nameAt(2), QStringLiteral("renamed.rs"));
        QTRY_COMPARE(m_view->selection().rows(10), QList<qint64>{1});

        // The selected file is deleted: it goes, and so does the selection.
        QVERIFY(QFile::remove(tree() + "/src/gamma.rs"));
        QTRY_COMPARE(m_store->total(), 2);
        QTRY_VERIFY(m_view->selection().isEmpty());
        QCOMPARE(nameAt(0), QStringLiteral("Alpha.rs"));
        QCOMPARE(nameAt(1), QStringLiteral("renamed.rs"));
    }

    void optionsAndErrors()
    {
        m_search->setText("ALPHA");
        QTRY_COMPARE(status(), QStringLiteral("2 items"));
        action("Match Case")->trigger();
        QTRY_COMPARE(status(), QStringLiteral("0 items"));
        action("Match Case")->trigger();
        QTRY_COMPARE(status(), QStringLiteral("2 items"));

        action("Enable Regex")->trigger();
        m_search->setText("^(alpha|song).*\\.(pdf|mp3)$");
        QTRY_COMPARE(status(), QStringLiteral("2 items"));
        m_search->setText("(");
        QTRY_VERIFY2(status().startsWith("regex:"), qPrintable(status()));
        action("Enable Regex")->trigger();
        m_search->setText("ext:mp3");
        QTRY_COMPARE(status(), QStringLiteral("1 item"));

        action("Folder")->trigger();
        m_search->setText("s");
        QTRY_COMPARE(status(), QStringLiteral("3 items")); // docs, music, src
        action("All")->trigger();
        m_search->clear();
    }

    void doubleClickAndShiftOpen()
    {
        UrlCatcher catcher;
        QDesktopServices::setUrlHandler("file", &catcher, "open");
        m_search->setText("beta");
        QTRY_COMPARE(status(), QStringLiteral("1 item"));
        QTRY_COMPARE(nameAt(0), QStringLiteral("beta.txt"));
        const QUrl beta = QUrl::fromLocalFile(tree() + "/docs/beta.txt");
        const int y = m_view->rowHeight() / 2;
        QHeaderView *h = m_view->header();
        const QPoint inName(h->sectionViewportPosition(ResultsView::ColName) + 40, y);
        const QPoint inPath(h->sectionViewportPosition(ResultsView::ColPath) + 40, y);

        // The name opens the item, and the window stays.
        QTest::mouseDClick(m_view->viewport(), Qt::LeftButton, {}, inName);
        QTRY_COMPARE(catcher.urls, QList<QUrl>{beta});
        QTest::qWait(400);
        QVERIFY(m_win->isVisible() && !m_win->isMinimized());

        // The path opens the item too, when set to.
        QSettings().setValue("general/pathDoubleClick", "item");
        catcher.urls.clear();
        QTest::mouseDClick(m_view->viewport(), Qt::LeftButton, {}, inPath);
        QTRY_COMPARE(catcher.urls, QList<QUrl>{beta});
        QSettings().remove("general/pathDoubleClick");
        QVERIFY(OptionsDialog::pathDoubleClickOpensFolder());

        // Shift+Enter from the search box opens the top result and puts the window away.
        catcher.urls.clear();
        m_view->selectOnly(0);
        m_search->setFocus();
        QTest::keyClick(m_search, Qt::Key_Return, Qt::ShiftModifier);
        QTRY_COMPARE(catcher.urls, QList<QUrl>{beta});
        QTRY_VERIFY(!m_win->isVisible() || m_win->isMinimized());
        m_win->bringToFront();
        QTRY_VERIFY(m_win->isVisible() && !m_win->isMinimized());

        // Shift+double-click does the same.
        catcher.urls.clear();
        QTest::mouseDClick(m_view->viewport(), Qt::LeftButton, Qt::ShiftModifier, inName);
        QTRY_COMPARE(catcher.urls, QList<QUrl>{beta});
        QTRY_VERIFY(!m_win->isVisible() || m_win->isMinimized());
        m_win->bringToFront();
        QTRY_VERIFY(m_win->isVisible() && !m_win->isMinimized());
        QTRY_VERIFY(m_win->isActiveWindow());

        QDesktopServices::unsetUrlHandler("file");
        m_search->clear();
        QTRY_COMPARE(status(), QStringLiteral("8 items"));
    }

    void terminalPlans()
    {
#ifndef Q_OS_MACOS
        // The Linux terminals (macOS has Terminal and iTerm instead).
        const Terminal::Plan open = Terminal::plan("konsole", {}, "/tmp/a b", {});
        QCOMPARE(open.program, QStringLiteral("konsole"));
        QCOMPARE(open.arguments, (QStringList{"--workdir", "/tmp/a b"}));
        QCOMPARE(open.workingDirectory, QStringLiteral("/tmp/a b"));
        const Terminal::Plan run = Terminal::plan("gnome-terminal", {}, "/d", {"x", "y z"});
        QCOMPARE(run.arguments, (QStringList{"--working-directory=/d", "--", "x", "y z"}));
#endif
        const Terminal::Plan custom = Terminal::plan("custom", "foot -D {dir} {cmd} --last", "/d", {"a", "b c"});
        QCOMPARE(custom.program, QStringLiteral("foot"));
        QCOMPARE(custom.arguments, (QStringList{"-D", "/d", "a", "b c", "--last"}));
        const Terminal::Plan appended = Terminal::plan("custom", "\"my term\" -e", "/d", {"a"});
        QCOMPARE(appended.program, QStringLiteral("my term"));
        QCOMPARE(appended.arguments, (QStringList{"-e", "a"}));
        QVERIFY(Terminal::plan("custom", "", "/d", {}).isNull());
        QCOMPARE(Terminal::choices().first().key, QStringLiteral("auto"));
        QCOMPARE(Terminal::choices().last().key, QStringLiteral("custom"));
    }

    void runInTerminalShowsOutputThenAShell()
    {
        // Not executable, run through its #! line; a quote and a space in the name.
        const QString script = m_dir.path() + "/it's a test.sh";
        QFile f(script);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("#!/bin/sh\necho \"hello from $0\"\nexit 3\n");
        f.close();
        const QStringList cmd = Terminal::runCommand(script);
        QCOMPARE(cmd.mid(0, 2), (QStringList{"sh", "-c"}));
        QCOMPARE(cmd.last(), script);
        QVERIFY(cmd.contains("/bin/sh"));
        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("SHELL", "/bin/echo"); // the shell left open afterwards; echo just says "-i"
        p.setProcessEnvironment(env);
        p.start(cmd.first(), cmd.mid(1));
        QVERIFY(p.waitForFinished(5000));
        const QString out = QString::fromUtf8(p.readAllStandardOutput());
        QVERIFY2(out.contains("hello from " + script), qPrintable(out));
        QVERIFY2(out.contains("[exited with code 3]"), qPrintable(out));
        QVERIFY2(out.trimmed().endsWith("-i"), qPrintable(out));
    }

    void aSecondLaunchRaisesTheOpenWindow()
    {
        QSettings().setValue("general/allowMultipleWindows", false);
        QCOMPARE(windowCount(), 1);
        LaunchRequest r;
        r.search = "song";
        MainWindow::handleLaunch(r);
        QCOMPARE(windowCount(), 1);
        QCOMPARE(m_search->text(), QStringLiteral("song"));
        QVERIFY(m_search->hasFocus());
        QVERIFY(m_search->hasSelectedText()); // typing replaces it
        QTRY_COMPARE(nameAt(0), QStringLiteral("song.mp3"));

        // With no search given, the old one is kept and selected.
        MainWindow::handleLaunch(LaunchRequest());
        QCOMPARE(windowCount(), 1);
        QCOMPARE(m_search->text(), QStringLiteral("song"));
        m_search->clear();
    }

    void multipleWindowsWhenAllowedOrAskedFor()
    {
        QSettings().setValue("general/allowMultipleWindows", true);
        MainWindow::handleLaunch(LaunchRequest());
        QCOMPARE(windowCount(), 2);
        QSettings().setValue("general/allowMultipleWindows", false);
        MainWindow::handleLaunch(LaunchRequest()); // raises, however many there are
        QCOMPARE(windowCount(), 2);
        LaunchRequest r;
        r.newWindow = true; // --new-window
        MainWindow::handleLaunch(r);
        QCOMPARE(windowCount(), 3);
        closeExtraWindows(m_win);
        QTRY_COMPARE(windowCount(), 1);
    }

    void instanceHandsTheLaunchOver()
    {
        const QString path = m_dir.path() + "/run/instance";
        QCOMPARE(int(Instance::forward(path, LaunchRequest())), int(Instance::NoInstance));
        // A socket file left behind by a crash is not an instance.
        QFile stale(path);
        QVERIFY(stale.open(QIODevice::WriteOnly));
        stale.close();
        QCOMPARE(int(Instance::forward(path, LaunchRequest())), int(Instance::NoInstance));

        Instance inst;
        QVERIFY(inst.listen(path));
        QList<LaunchRequest> got;
        connect(&inst, &Instance::requested, this, [&got](const LaunchRequest &r) { got << r; });
        LaunchRequest r;
        r.search = "two words";
        r.newWindow = true;
        r.activationToken = "tok-1";
        std::atomic<int> result{-1};
        std::thread t([&] { result = int(Instance::forward(path, r)); });
        QTRY_VERIFY(result >= 0);
        t.join();
        QCOMPARE(result.load(), int(Instance::Handled));
        QCOMPARE(got.size(), 1);
        QCOMPARE(got[0].search, QStringLiteral("two words"));
        QVERIFY(got[0].newWindow);
        QCOMPARE(got[0].activationToken, QStringLiteral("tok-1"));
    }

    void shortcutsCanBeChanged()
    {
        const QKeySequence orig(Qt::CTRL | Qt::Key_I), mine(Qt::CTRL | Qt::ALT | Qt::Key_M);
        QCOMPARE(action("Match Case")->shortcut(), orig);
        Shortcuts::save("search.matchCase", {mine}, {orig});
        MainWindow::applyShortcutsToAll();
        QCOMPARE(action("Match Case")->shortcut(), mine);
        QVERIFY(!action("Match Case")->isChecked());
        m_win->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(m_win)); // shortcuts only fire in the active window
        QTest::keyClick(m_win, Qt::Key_M, Qt::ControlModifier | Qt::AltModifier);
        QVERIFY(action("Match Case")->isChecked());
        QTest::keyClick(m_win, Qt::Key_I, Qt::ControlModifier); // the old key does nothing now
        QVERIFY(action("Match Case")->isChecked());
        action("Match Case")->trigger();

        // A removed shortcut stays removed; going back to the default forgets the override.
        Shortcuts::save("search.matchCase", {}, {orig});
        MainWindow::applyShortcutsToAll();
        QVERIFY(action("Match Case")->shortcut().isEmpty());
        Shortcuts::save("search.matchCase", {orig}, {orig});
        MainWindow::applyShortcutsToAll();
        QCOMPARE(action("Match Case")->shortcut(), orig);
        QVERIFY(!QSettings().contains("shortcuts/search.matchCase"));
    }

    void optionsDialogEditsShortcuts()
    {
        const QList<CommandInfo> cmds = {
            {"t.one", "Test > One", {QKeySequence(Qt::CTRL | Qt::Key_1)}},
            {"t.two", "Test > Two", {}},
        };
        QSettings().remove("shortcuts/t.one");
        QSettings().remove("shortcuts/t.two");
        OptionsDialog dlg(cmds);
        auto *list = dlg.findChild<QTreeWidget *>("commandList");
        auto *keys = dlg.findChild<QListWidget *>("keyList");
        auto *multi = dlg.findChild<QCheckBox *>("allowMultiple");
        QVERIFY(list && keys && multi);
        QCOMPARE(list->topLevelItemCount(), 2);
        const QString one = QKeySequence(Qt::CTRL | Qt::Key_1).toString(QKeySequence::NativeText);
        QCOMPARE(list->topLevelItem(0)->text(1), one);

        // Give "Two" the key "One" has: it moves.
        list->setCurrentItem(list->topLevelItem(1));
        dlg.addShortcut("t.two", QKeySequence(Qt::CTRL | Qt::Key_1));
        QVERIFY(list->topLevelItem(0)->text(1).isEmpty());
        QCOMPARE(list->topLevelItem(1)->text(1), one);
        QCOMPARE(keys->count(), 1);

        // A command can have several keys.
        dlg.addShortcut("t.two", QKeySequence(Qt::CTRL | Qt::Key_2));
        QCOMPARE(keys->count(), 2);
        QVERIFY(list->topLevelItem(1)->font(1).bold()); // changed from its default

        multi->setChecked(true);
        dlg.accept();
        QCOMPARE(Shortcuts::effective("t.one", cmds[0].defaultKeys), Shortcuts::Keys());
        const Shortcuts::Keys two{QKeySequence(Qt::CTRL | Qt::Key_1), QKeySequence(Qt::CTRL | Qt::Key_2)};
        QCOMPARE(Shortcuts::effective("t.two", cmds[1].defaultKeys), two);
        QVERIFY(OptionsDialog::allowMultipleWindows());

        // Restore Defaults on the Keyboard page puts both back (once saved).
        OptionsDialog again(cmds);
        again.showPage("Keyboard");
        QCOMPARE(again.currentPage(), QStringLiteral("Keyboard"));
        again.restorePageDefaults();
        again.accept();
        QCOMPARE(Shortcuts::effective("t.one", cmds[0].defaultKeys), cmds[0].defaultKeys);
        QVERIFY(!QSettings().contains("shortcuts/t.one"));
        QVERIFY(!QSettings().contains("shortcuts/t.two"));
        QSettings().setValue("general/allowMultipleWindows", false);
    }

    void ctrlFGoesBackToTheSearchBox()
    {
        m_win->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(m_win));
        m_search->setText("rs");
        QTRY_COMPARE(status(), QStringLiteral("2 items"));
        // Both Ctrl+F and Ctrl+L, from the list, with the text chosen to type over.
        for (Qt::Key key : {Qt::Key_F, Qt::Key_L}) {
            QTest::keyClick(m_search, Qt::Key_Down);
            QVERIFY(m_view->hasFocus());
            QTest::keyClick(m_view, key, Qt::ControlModifier);
            QVERIFY(m_search->hasFocus());
            QCOMPARE(m_search->selectedText(), QStringLiteral("rs"));
        }
        QCOMPARE(action("Focus Search Box")->shortcuts(),
                 (QList<QKeySequence>{QKeySequence(Qt::CTRL | Qt::Key_F), QKeySequence(Qt::CTRL | Qt::Key_L)}));
        m_search->clear();
    }

    void severalKeysWorkInTheWindow()
    {
        const QKeySequence orig(Qt::CTRL | Qt::Key_I), extra(Qt::CTRL | Qt::ALT | Qt::Key_J);
        Shortcuts::save("search.matchCase", {orig, extra}, {orig});
        MainWindow::applyShortcutsToAll();
        QCOMPARE(action("Match Case")->shortcuts().size(), 2);
        m_win->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(m_win));
        QTest::keyClick(m_win, Qt::Key_J, Qt::ControlModifier | Qt::AltModifier);
        QVERIFY(action("Match Case")->isChecked());
        QTest::keyClick(m_win, Qt::Key_I, Qt::ControlModifier);
        QVERIFY(!action("Match Case")->isChecked());
        Shortcuts::save("search.matchCase", {orig}, {orig});
        MainWindow::applyShortcutsToAll();
        QVERIFY(!QSettings().contains("shortcuts/search.matchCase"));
    }

    void optionsOpenWithCtrlComma()
    {
        QCOMPARE(action("Options…")->shortcut(), QKeySequence(Qt::CTRL | Qt::Key_Comma));
        m_win->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(m_win));
        bool opened = false;
        QTimer::singleShot(50, [&opened] {
            if (auto *dlg = qobject_cast<OptionsDialog *>(QApplication::activeModalWidget())) {
                opened = true;
                dlg->reject();
            }
        });
        QTest::keyClick(m_win, Qt::Key_Comma, Qt::ControlModifier);
        QVERIFY(opened);
    }

    void optionsSearch()
    {
        OptionsDialog dlg(QList<CommandInfo>{
            {"file.copyPath", "File > Copy Full Path", {QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_C)}},
            {"search.regex", "Search > Enable Regex", {QKeySequence(Qt::CTRL | Qt::Key_R)}},
        });
        dlg.show();
        QVERIFY(QTest::qWaitForWindowActive(&dlg));
        auto *search = dlg.findChild<QLineEdit *>("settingsSearch");
        auto *pages = dlg.findChild<QTreeWidget *>("pageList");
        auto *list = dlg.findChild<QTreeWidget *>("commandList");
        auto *regex = dlg.findChild<QCheckBox *>("regex");
        QVERIFY(search && pages && list && regex);
        auto visiblePages = [pages] {
            QStringList out;
            for (int i = 0; i < pages->topLevelItemCount(); ++i)
                if (!pages->topLevelItem(i)->isHidden())
                    out << pages->topLevelItem(i)->text(0);
            return out;
        };
        QCOMPARE(visiblePages(), (QStringList{"General", "View", "Search", "Terminal", "Keyboard"}));

        // "/" goes to the search box from elsewhere in the dialog.
        pages->setFocus();
        QTest::keyClick(pages, Qt::Key_Slash);
        QVERIFY(search->hasFocus());

        QTest::keyClicks(search, "regular");
        QCOMPARE(visiblePages(), QStringList{"Search"}); // the regex switch's text and the page's keywords
        QCOMPARE(dlg.currentPage(), QStringLiteral("Search"));
        QVERIFY(!regex->styleSheet().isEmpty()); // highlighted

        search->clear();
        QTest::keyClicks(search, "copy path");
        QCOMPARE(dlg.currentPage(), QStringLiteral("Keyboard"));
        QVERIFY(!list->topLevelItem(0)->isHidden());
        QVERIFY(list->topLevelItem(1)->isHidden()); // only the matching command
        QVERIFY(regex->styleSheet().isEmpty());

        search->clear();
        QTest::keyClicks(search, "dark");
        QCOMPARE(dlg.currentPage(), QStringLiteral("View"));

        search->clear();
        QTest::keyClicks(search, "zzzz");
        QVERIFY(visiblePages().isEmpty());
        QVERIFY(dlg.findChild<QLabel *>("noMatch")->isVisible());

        // The first Esc clears the search, it does not close the dialog.
        QTest::keyClick(search, Qt::Key_Escape);
        QVERIFY(search->text().isEmpty());
        QVERIFY(dlg.isVisible());
        QCOMPARE(visiblePages().size(), 5);
        QVERIFY(!list->topLevelItem(1)->isHidden());
        dlg.reject();
    }

    void toggleHidesTheActiveWindow()
    {
        QSettings().setValue("general/clearSearchOnShow", false);
        m_search->setText("song");
        m_win->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(m_win));
        LaunchRequest r;
        r.toggle = true;
        r.activationToken = "tok-2";
        MainWindow::handleLaunch(r);
        // Hidden, not minimized: off the taskbar and Alt+Tab, but still there.
        QVERIFY(!m_win->isVisible());
        QCOMPARE(windowCount(), 0);
        MainWindow::handleLaunch(r);
        QTRY_VERIFY(m_win->isVisible());
        QVERIFY(!m_win->isMinimized());
        QCOMPARE(windowCount(), 1);
        QVERIFY(qEnvironmentVariableIsEmpty("XDG_ACTIVATION_TOKEN")); // never left behind
        QCOMPARE(m_search->text(), QStringLiteral("song"));

        // "Start with an empty search" when brought to the front.
        QSettings().setValue("general/clearSearchOnShow", true);
        MainWindow::handleLaunch(LaunchRequest());
        QVERIFY(m_search->text().isEmpty());
        QSettings().setValue("general/clearSearchOnShow", false);
    }

    void excludeAFolderFromTheResults()
    {
        m_search->setText("rs");
        QTRY_COMPARE(status(), QStringLiteral("2 items"));
        QTest::keyClick(m_search, Qt::Key_Down);
        QCOMPARE(nameAt(m_view->currentRow()), QStringLiteral("Alpha.rs"));

        // Right-click > Exclude from Results offers the folders it is in, innermost first.
        QStringList offered;
        auto *t = new QTimer;
        QObject::connect(t, &QTimer::timeout, [&, t] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            t->deleteLater();
            for (QAction *a : menu->actions()) {
                if (a->text().remove('&') != QLatin1String("Exclude from Results") || !a->menu())
                    continue;
                for (QAction *choice : a->menu()->actions())
                    offered << choice->text().replace(QLatin1String("&&"), QLatin1String("&"));
                for (QAction *choice : a->menu()->actions())
                    if (choice->text() == tree() + "/src")
                        choice->trigger();
            }
            menu->close();
        });
        t->start(10);
        emit m_view->contextMenuRequested(m_view->mapToGlobal(QPoint(20, 20)));
        QVERIFY2(offered.size() >= 3, qPrintable(offered.join(", ")));
        QCOMPARE(offered[0], tree() + "/src");
        QCOMPARE(offered[1], tree());
        QCOMPARE(OptionsDialog::excludedFolders(), QStringList{tree() + "/src"});
        QTRY_COMPARE(status(), QStringLiteral("0 items  ·  1 folder excluded"));

        // alpha report.pdf and beta.txt, but not Alpha.rs or renamed.rs in src.
        m_search->setText("a");
        QTRY_COMPARE(status(), QStringLiteral("2 items  ·  1 folder excluded"));

        // excluded: looks in the excluded folder anyway, and says so.
        m_search->setText("excluded: rs");
        QTRY_COMPARE(status(), QStringLiteral("2 items  ·  excluded folders included"));
        m_search->setText("rs");
        QTRY_COMPARE(status(), QStringLiteral("0 items  ·  1 folder excluded"));

        OptionsDialog::setExcludedFolders({});
        MainWindow::applySettingsToAll(false);
        m_search->setText("rs");
        QTRY_COMPARE(status(), QStringLiteral("2 items"));
        m_search->clear();
    }

    QLineEdit *renameEditor() const { return m_view->findChild<QLineEdit *>("renameEdit"); }
    // Close the next message box, keeping its text.
    static void dismissNextBox(QString *text)
    {
        auto *t = new QTimer;
        QObject::connect(t, &QTimer::timeout, [t, text] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                *text = box->text();
                box->buttons().first()->click();
                t->deleteLater();
            }
        });
        t->start(10);
    }

    // Keys reach the menu commands only in the active window, which the
    // offscreen platform forgets about after a message box.
    void activateMainWindow()
    {
        m_win->bringToFront();
        m_win->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(m_win));
    }

    void renameInPlace()
    {
        closeExtraWindows(m_win);
        activateMainWindow();
        m_search->setText("beta");
        QTRY_COMPARE(status(), QStringLiteral("1 item"));
        QTest::keyClick(m_search, Qt::Key_Down);
        QCOMPARE(nameAt(m_view->currentRow()), QStringLiteral("beta.txt"));

        // It is on the right-click menu, and F2 opens the name for editing
        // with the part before the extension chosen.
        QAction *rename = action("Rename");
        QVERIFY(rename);
        QCOMPARE(rename->shortcut(), QKeySequence(Qt::Key_F2));
        QTest::keyClick(m_view, Qt::Key_F2);
        QLineEdit *ed = renameEditor();
        QVERIFY(ed && ed->isVisible());
        QVERIFY(ed->hasFocus());
        QCOMPARE(ed->text(), QStringLiteral("beta.txt"));
        QCOMPARE(ed->selectedText(), QStringLiteral("beta"));
        // F2 again takes in the extension too.
        QTest::keyClick(ed, Qt::Key_F2);
        QCOMPARE(ed->selectedText(), QStringLiteral("beta.txt"));
        QTest::keyClick(ed, Qt::Key_F2);
        QCOMPARE(ed->selectedText(), QStringLiteral("beta"));

        // Delete edits the name; it does not move the file to the trash.
        QTest::keyClick(ed, Qt::Key_Delete);
        QCOMPARE(ed->text(), QStringLiteral(".txt"));
        QTest::keyClick(ed, Qt::Key_Escape);
        QVERIFY(!ed->isVisible());
        QVERIFY(m_view->hasFocus());
        QVERIFY(QFile::exists(tree() + "/docs/beta.txt"));

        // Enter renames it. The list shows the new name at once and keeps
        // it selected once the index has caught up.
        m_search->setText("txt");
        QTRY_COMPARE(status(), QStringLiteral("1 item"));
        QTest::keyClick(m_search, Qt::Key_Down);
        QTest::keyClick(m_view, Qt::Key_F2);
        QTest::keyClicks(ed, "notes");
        QTest::keyClick(ed, Qt::Key_Return);
        QTRY_VERIFY(QFile::exists(tree() + "/docs/notes.txt"));
        QVERIFY(!QFile::exists(tree() + "/docs/beta.txt"));
        QTRY_COMPARE(nameAt(0), QStringLiteral("notes.txt"));
        write("docs/later.txt", 1); // the results change, the selection stays
        QTRY_COMPARE(m_store->total(), 2);
        QTRY_COMPARE(nameAt(1), QStringLiteral("notes.txt"));
        QTRY_COMPARE(m_view->selection().rows(10), QList<qint64>{1});
        QCOMPARE(m_view->currentRow(), 1);

        // A name that is taken: nothing is replaced, the reason is shown and
        // the editor comes back to fix it.
        QTest::keyClick(m_view, Qt::Key_F2);
        QTest::keyClicks(ed, "later");
        QString said;
        dismissNextBox(&said);
        QTest::keyClick(ed, Qt::Key_Return);
        QTRY_VERIFY(said.contains("already"));
        QTRY_VERIFY(ed->isVisible());
        QCOMPARE(ed->text(), QStringLiteral("later.txt"));
        QTest::keyClick(ed, Qt::Key_Escape);
        activateMainWindow();
        QVERIFY(m_view->hasFocus());
        QCOMPARE(QFileInfo(tree() + "/docs/later.txt").size(), 1);
        QCOMPARE(QFileInfo(tree() + "/docs/notes.txt").size(), 10);

        // A slash is not allowed in a name.
        QTest::keyClick(m_view, Qt::Key_F2);
        QTest::keyClicks(ed, "a/b");
        said.clear();
        dismissNextBox(&said);
        QTest::keyClick(ed, Qt::Key_Return);
        QTRY_VERIFY(said.contains("/"));
        QTRY_VERIFY(ed->isVisible());
        QTest::keyClick(ed, Qt::Key_Escape);
        activateMainWindow();

        // Clicking another row keeps what was typed, and renames from the
        // right-click menu too.
        QTest::keyClick(m_view, Qt::Key_F2);
        QTest::keyClicks(ed, "beta");
        QTest::mouseClick(m_view->viewport(), Qt::LeftButton, {}, QPoint(40, m_view->rowHeight() / 2));
        QTRY_VERIFY(QFile::exists(tree() + "/docs/beta.txt"));
        QVERIFY(!ed->isVisible());
        QVERIFY(QFile::remove(tree() + "/docs/later.txt"));
        QTRY_COMPARE(m_store->total(), 1);
        QTRY_COMPARE(nameAt(0), QStringLiteral("beta.txt"));
        m_view->selectOnly(0);
        auto *t = new QTimer;
        QObject::connect(t, &QTimer::timeout, [t] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            t->deleteLater();
            for (QAction *a : menu->actions())
                if (a->text().remove('&') == QLatin1String("Rename"))
                    menu->setActiveAction(a);
            QTest::keyClick(menu, Qt::Key_Return);
        });
        t->start(10);
        emit m_view->contextMenuRequested(m_view->mapToGlobal(QPoint(20, 20)));
        QTRY_VERIFY(ed->isVisible());
        QCOMPARE(ed->selectedText(), QStringLiteral("beta"));
        QTest::keyClick(ed, Qt::Key_Escape);
        m_search->clear();
    }

    void renameHelper()
    {
        const QString d = m_dir.path() + "/ops";
        QVERIFY(QDir().mkpath(d + "/folder"));
        QFile f(d + "/one");
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        QFile g(d + "/two");
        QVERIFY(g.open(QIODevice::WriteOnly));
        g.close();
        QString error;
        QVERIFY(!FileOps::rename(d + "/one", d + "/two", &error));
        QVERIFY(error.contains("already"));
        QVERIFY(!FileOps::rename(d + "/missing", d + "/three", &error));
        QVERIFY(!error.isEmpty());
        QVERIFY2(FileOps::rename(d + "/one", d + "/One", &error), qPrintable(error));
        QVERIFY(QDir(d).entryList(QDir::Files).contains("One"));
        QVERIFY2(FileOps::rename(d + "/folder", d + "/renamed folder", &error), qPrintable(error));
        QVERIFY(QFileInfo(d + "/renamed folder").isDir());
        QVERIFY(FileOps::invalidNameReason("ok name.txt").isEmpty());
        QVERIFY(!FileOps::invalidNameReason("").isEmpty());
        QVERIFY(!FileOps::invalidNameReason("  ").isEmpty());
        QVERIFY(!FileOps::invalidNameReason("..").isEmpty());
        QVERIFY(!FileOps::invalidNameReason("a/b").isEmpty());
#ifdef Q_OS_WIN
        QVERIFY(!FileOps::invalidNameReason("a:b").isEmpty());
        QVERIFY(!FileOps::invalidNameReason("con.txt").isEmpty());
        QVERIFY(!FileOps::invalidNameReason("trailing.").isEmpty());
#endif
    }

    void survivesADaemonRestart()
    {
        QTRY_COMPARE(m_store->total(), 8); // 5 files, 3 folders
        m_daemon.terminate();
        QVERIFY(m_daemon.waitForFinished());
        QTRY_VERIFY(status().startsWith("Not connected"));
        write("docs/made while down.txt", 1);
        m_daemon.start();
        QVERIFY(m_daemon.waitForStarted());
        // Reconnects by itself and shows the file created in the meantime.
        QTRY_COMPARE_WITH_TIMEOUT(status(), QStringLiteral("9 items"), 15000);
    }

    // Windows cloud files (Nextcloud/OneDrive virtual files) and macOS File
    // Provider: what counts as "contents not on this device yet".
    void remotePlaceholderAttributes()
    {
        // Seen on a Nextcloud virtual-files folder: a cloud-only file, and a
        // folder whose contents are not listed yet.
        QVERIFY(Platform::attributesMeanNotOnDevice(0x401620));
        QVERIFY(Platform::attributesMeanNotOnDevice(0x501010));
        QVERIFY(Platform::attributesMeanNotOnDevice(0x40000)); // RECALL_ON_OPEN
        QVERIFY(Platform::attributesMeanNotOnDevice(0x1000));  // OFFLINE
        // Pinned or downloaded placeholders, and ordinary files, open locally.
        QVERIFY(!Platform::attributesMeanNotOnDevice(0x620));
        QVERIFY(!Platform::attributesMeanNotOnDevice(0x80620)); // + PINNED
        QVERIFY(!Platform::attributesMeanNotOnDevice(0x20));
        QVERIFY(!Platform::attributesMeanNotOnDevice(0x10));
        QVERIFY(!Platform::attributesMeanNotOnDevice(0xFFFFFFFFu)); // INVALID_FILE_ATTRIBUTES
        QVERIFY(Platform::flagsMeanDataless(0x40000000));
        QVERIFY(!Platform::flagsMeanDataless(0x8000)); // UF_COMPRESSED etc.
        write("plain.bin", 4);
        QVERIFY(!Platform::isCloudPlaceholder(tree() + "/plain.bin"));
    }

    void remoteLocalCopy()
    {
        RemoteServer server;
        QVERIFY(server.start());
        write("mounted/clip.mp4", 8);
        const QString local = QDir::toNativeSeparators(tree() + "/mounted/clip.mp4");
        server.row.insert("local", local);
        MainWindow win({});
        win.show();
        auto *store = win.findChild<ResultStore *>();
        auto *view = win.findChild<ResultsView *>();
        QTRY_VERIFY(store->cached(0));
        const Row row = *store->cached(0);
        QVERIFY(row.isRemote());
        QCOMPARE(row.remote, "Nextcloud");
        QCOMPARE(row.remotePath, "Videos/clip.mp4");
        QCOMPARE(row.localPath, local);
        QCOMPARE(row.openablePath(), local); // an ordinary file, not a cloud placeholder
        QCOMPARE(row.webUrl, server.row["web"].toString());
        QCOMPARE(row.path(), QDir::toNativeSeparators("Nextcloud:/Videos/clip.mp4"));
        view->selectOnly(0);
        QTest::keyClick(view, Qt::Key_Return);
        QCOMPARE(server.catcher.urls, QList<QUrl>{QUrl::fromLocalFile(local)});
        QVERIFY(server.downloads.isEmpty());
        QCOMPARE(RemoteCache::usage().files, 0);

        QVERIFY(view->editName());
        auto *editor = view->findChild<QLineEdit *>("renameEdit");
        editor->setText("movie.mp4");
        QTest::keyClick(editor, Qt::Key_Return);
        const QString renamed = QDir::toNativeSeparators(tree() + "/mounted/movie.mp4");
        QTRY_VERIFY(QFileInfo::exists(renamed));
        QCOMPARE(store->cached(0)->localPath, renamed);
        QCOMPARE(store->cached(0)->remotePath, "Videos/movie.mp4");
        QTest::keyClick(view, Qt::Key_Return);
        QCOMPARE(server.catcher.urls.last(), QUrl::fromLocalFile(renamed));
        QVERIFY(server.downloads.isEmpty());
    }

    void remoteFolderInBrowser()
    {
        RemoteServer server;
        QVERIFY(server.start());
        server.row.insert("p", QDir::toNativeSeparators("Nextcloud:/"));
        server.row.insert("n", "Videos");
        server.row.insert("rpath", "Videos");
        server.row.insert("d", true);
        server.row.insert("web", "https://example.org/files?dir=/Videos");
        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        QCOMPARE(store->cached(0)->path(), QDir::toNativeSeparators("Nextcloud:/Videos"));
        view->selectOnly(0);
        QTest::keyClick(view, Qt::Key_Return);
        const QUrl web(server.row["web"].toString());
        QCOMPARE(server.catcher.urls, QList<QUrl>{web});
        emit view->activated(ResultsView::ColPath, Qt::NoModifier);
        QCOMPARE(server.catcher.urls, (QList<QUrl>{web, web}));
        QVERIFY(server.downloads.isEmpty());
    }

    void remoteDownloadAndReuse()
    {
        RemoteServer server;
        QVERIFY(server.start());
        MainWindow win({});
        win.show();
        auto *store = win.findChild<ResultStore *>();
        auto *view = win.findChild<ResultsView *>();
        QTRY_VERIFY(store->cached(0));
        Row row = *store->cached(0);
        view->selectOnly(0);
        view->setFocus();
        QTRY_VERIFY(view->hasFocus());
        QTest::keyClick(view, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QApplication::clipboard()->text(), row.path());
        QVERIFY(!QApplication::clipboard()->mimeData()->hasUrls());
        QVERIFY(!view->editName());
        QTest::keyClick(view, Qt::Key_Return);
        QTRY_COMPARE(server.catcher.urls.size(), 1);
        const QString path = m_dir.filePath("cache/Nextcloud/Videos/clip.mp4");
        QCOMPARE(server.catcher.urls.first(), QUrl::fromLocalFile(path));
        QCOMPARE(server.downloads.size(), 1);
        QCOMPARE(server.downloads.first(), (QJsonObject{{"op", "download"}, {"remote", row.remote}, {"path", row.remotePath}}));
        QFile cached(path);
        QVERIFY(cached.open(QIODevice::ReadOnly));
        QCOMPARE(cached.readAll(), server.payload);
        cached.close();
        QCOMPARE(QFileInfo(path).lastModified().toSecsSinceEpoch(), row.mtime);
        QVERIFY(!QFile::exists(path + ".part"));
        QTest::keyClick(view, Qt::Key_Return);
        QCOMPARE(server.catcher.urls.size(), 2);
        QCOMPARE(server.downloads.size(), 1);
        QTest::keyClick(view, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QApplication::clipboard()->mimeData()->urls(), server.catcher.urls.mid(0, 1));
        row.mtime += 2;
        QCOMPARE(RemoteCache::lookup(row), path);
        row.mtime++;
        QVERIFY(RemoteCache::lookup(row).isEmpty());
        row.mtime = 0;
        row.size++;
        QVERIFY(RemoteCache::lookup(row).isEmpty());
        QVERIFY(contextActions(view, "Free Up Space").contains("Free Up Space"));
        QVERIFY(!QFile::exists(path));
    }

    void remoteDownloadFailureAndRetry()
    {
        RemoteServer server;
        QVERIFY(server.start());
        const auto success = server.reply;
        server.reply = [](QLocalSocket *socket) {
            socket->write("{\"ok\":true,\"size\":8}\nshort");
            socket->disconnectFromServer();
        };
        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        const QString path = RemoteCache::pathFor(*store->cached(0));
        view->selectOnly(0);
        QTest::keyClick(view, Qt::Key_Return);
        auto retry = [&win]() -> QPushButton * {
            for (auto *button : win.findChildren<QPushButton *>())
                if (button->isVisible() && button->text() == "Retry")
                    return button;
            return nullptr;
        };
        QTRY_VERIFY(retry());
        QVERIFY(!QFile::exists(path + ".part"));
        QVERIFY(!QFile::exists(path));
        QVERIFY(server.catcher.urls.isEmpty());
        QFile stale(path);
        QVERIFY(stale.open(QIODevice::WriteOnly));
        QCOMPARE(stale.write("old"), 3);
        stale.close();
        server.reply = [](QLocalSocket *socket) {
            socket->write("{\"ok\":false,\"error\":\"Not available\"}\n");
            socket->disconnectFromServer();
        };
        retry()->click();
        QTRY_VERIFY(retry());
        QCOMPARE(server.downloads.size(), 2);
        QVERIFY(!QFile::exists(path + ".part"));
        QVERIFY(stale.open(QIODevice::ReadOnly));
        QCOMPARE(stale.readAll(), QByteArray("old"));
        stale.close();
        QVERIFY(server.catcher.urls.isEmpty());
        server.reply = success;
        retry()->click();
        QTRY_COMPARE(server.catcher.urls.size(), 1);
        QCOMPARE(server.catcher.urls.first(), QUrl::fromLocalFile(path));
        QCOMPARE(RemoteCache::lookup(*store->cached(0)), path);
    }

    void remoteCancelAndUnknownSize()
    {
        RemoteServer server;
        QVERIFY(server.start());
        QLocalSocket *stream = nullptr;
        server.reply = [&stream](QLocalSocket *socket) {
            stream = socket;
            stream->write("{\"ok\":tr");
        };
        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        const QString path = RemoteCache::pathFor(*store->cached(0));
        view->selectOnly(0);
        QTest::keyClick(view, Qt::Key_Return);
        QTRY_VERIFY(stream);
        stream->write("ue,\"size\":null}\n" + QByteArray(70000, 'x'));
        QTRY_VERIFY(QFileInfo(path + ".part").size() > 0);
        QCOMPARE(win.findChild<QProgressBar *>("downloadProgress")->maximum(), 0);
        RemoteCache::clear();
        QVERIFY(QFile::exists(path + ".part"));
        win.findChild<QPushButton *>("cancelDownload")->click();
        QVERIFY(!QFile::exists(path + ".part"));
        QVERIFY(!QFile::exists(path));
        QTRY_COMPARE(stream->state(), QLocalSocket::UnconnectedState);
        QVERIFY(server.catcher.urls.isEmpty());
        server.reply = [&server](QLocalSocket *socket) {
            socket->write("{\"ok\":true}\n" + server.payload);
            socket->disconnectFromServer();
        };
        QTest::keyClick(view, Qt::Key_Return);
        QTRY_COMPARE(server.catcher.urls.size(), 1);
        QCOMPARE(RemoteCache::lookup(*store->cached(0)), path);
    }

    void remotePinAndOpenOffline()
    {
        RemoteServer server;
        QVERIFY(server.start());
        write("mount/clip.mp4", 8);
        const QString local = tree() + "/mount/clip.mp4";
        server.row.insert("local", local);
        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        const Row row = *store->cached(0);
        view->selectOnly(0);
        QSignalSpy changes(RemoteCache::pinEvents(), &RemoteCache::PinEvents::changed);
        const QString keep = "Always Keep on This Device";
        const auto actions = contextActions(view, keep);
        QVERIFY(actions.contains(keep));
        QVERIFY(!actions.contains("Free Up Space"));
        QTRY_VERIFY(RemoteCache::isPinned(row));
        QCOMPARE(changes.size(), 1);
        QVERIFY(server.catcher.urls.isEmpty());
        QCOMPARE(server.downloads.size(), 1);
        QCOMPARE(server.downloads.first(), (QJsonObject{{"op", "download"}, {"remote", row.remote}, {"path", row.remotePath}}));
        const QString path = m_dir.filePath("offline/Nextcloud/Videos/clip.mp4");
        QCOMPARE(RemoteCache::offlinePathFor(row), path);
        QFile copy(path);
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), server.payload);
        copy.close();
        QCOMPARE(QFileInfo(path).lastModified().toSecsSinceEpoch(), row.mtime);
        QCOMPARE(RemoteCache::offlineStats().bytes, server.payload.size());
        QCOMPARE(RemoteCache::usage().files, 0);
        RemoteCache::trim(0);
        RemoteCache::clear();
        RemoteCache::refreshPinnedIndex();
        QVERIFY(RemoteCache::isPinned(row));

        // A pin wins even over a live mount. Losing both the mount and
        // the daemon's download listener must not affect opening or copying.
        server.close();
        QTest::keyClick(view, Qt::Key_Return);
        const QUrl url = QUrl::fromLocalFile(path);
        QCOMPARE(server.catcher.urls, QList<QUrl>{url});
        QVERIFY(QFile::remove(local));
        QTest::keyClick(view, Qt::Key_Return);
        QCOMPARE(server.catcher.urls, (QList<QUrl>{url, url}));
        QCOMPARE(server.downloads.size(), 1);
        // The context menu earlier can leave the window inactive (macOS),
        // and only the active window takes focus and shortcuts.
        win.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&win));
        view->setFocus();
        QTRY_VERIFY(view->hasFocus());
        QTest::keyClick(view, Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QApplication::clipboard()->mimeData()->urls(), QList<QUrl>{url});
        QVERIFY(!view->editName());

        const QString cached = RemoteCache::pathFor(row);
        QVERIFY(QDir().mkpath(QFileInfo(cached).path()));
        QVERIFY(copy.copy(cached));
        const auto pinned = contextActions(view, "Free Up Space");
        QVERIFY(!pinned.contains(keep));
        QVERIFY(pinned.contains("Properties"));
        QVERIFY(pinned.contains("Free Up Space"));
        QVERIFY(!RemoteCache::isPinned(row));
        QVERIFY(!QFileInfo::exists(path));
        QVERIFY(!QFileInfo::exists(cached));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("offline/Nextcloud")));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("cache/Nextcloud/Videos")));
        QVERIFY(QDir(m_dir.filePath("offline")).exists());
    }

    void remotePinSelectionAndFreeFolder()
    {
        RemoteServer server;
        QVERIFY(server.start());
        auto other = server.row;
        other["n"] = "other.mp4";
        other["rpath"] = "Videos/nested/other.mp4";
        server.extraRows.append(other);
        server.extraRows.append(QJsonObject{{"remote", "Nextcloud"}, {"rpath", "Videos"}, {"n", "Videos"}, {"d", true}});
        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(2));
        const Row first = *store->cached(0), second = *store->cached(1), folder = *store->cached(2);
        view->selectOnly(0);
        QTest::keyClick(view, Qt::Key_Down, Qt::ShiftModifier);
        QTest::keyClick(view, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(view->selection().count(), 3);
        contextActions(view, "Always Keep on This Device");
        QTRY_VERIFY(RemoteCache::isPinned(second));
        QVERIFY(RemoteCache::isPinned(first));
        QCOMPARE(server.downloads.size(), 2);
        QVERIFY(server.catcher.urls.isEmpty());
        QVERIFY(RemoteCache::hasPinnedUnder(folder));
        const QString cached = RemoteCache::pathFor(second);
        QVERIFY(QDir().mkpath(QFileInfo(cached).path()));
        QVERIFY(QFile::copy(RemoteCache::offlinePathFor(second), cached));
        view->selectOnly(2);
        const auto actions = contextActions(view, "Free Up Space");
        QVERIFY(!actions.contains("Always Keep on This Device"));
        QVERIFY(actions.contains("Free Up Space"));
        QVERIFY(!RemoteCache::isPinned(first));
        QVERIFY(!RemoteCache::isPinned(second));
        QVERIFY(!RemoteCache::hasPinnedUnder(folder));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("offline/Nextcloud")));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("cache/Nextcloud/Videos")));
    }

    void remoteDeleteChoices()
    {
        RemoteServer server;
        QVERIFY(server.start());
        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        const Row row = *store->cached(0);
        view->selectOnly(0);
        QAction *trash = nullptr;
        for (QAction *a : win.findChildren<QAction *>())
            if (a->text().remove('&') == "Move to Trash")
                trash = a;
        QVERIFY(trash);
        // Delete is for the list, not the search box.
        win.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&win));
        view->setFocus();
        QTRY_VERIFY(view->hasFocus());

        // An item only on the server: the menu offers to delete it, and
        // Enter in the question cancels rather than deletes.
        const auto actions = contextActions(view);
        QVERIFY(actions.contains("Delete…"));
        QVERIFY(!actions.contains("Move to Trash"));
        QCOMPARE(trash->text().remove('&'), "Move to Trash");
        QStringList seen;
        answerWith("Cancel", &seen);
        trash->trigger();
        QVERIFY2(seen.contains("Delete from Nextcloud"), qPrintable(seen.join(" | ")));
        QVERIFY(!seen.contains("Delete Local Copy"));
        QVERIFY(seen.contains("default=Cancel"));
        QVERIFY(seen.last().contains("Deleted files"));
        QVERIFY(server.deletes.isEmpty());

        answerWith("Delete from Nextcloud", &seen);
        trash->trigger();
        QTRY_COMPARE(server.deletes.size(), 1);
        QCOMPARE(server.deletes.first(), (QJsonObject{{"op", "delete"}, {"qid", 1}, {"remote", "Nextcloud"}, {"path", "Videos/clip.mp4"}}));
        QTRY_COMPARE(win.statusBar()->currentMessage(), "Deleted from Nextcloud.");

        // With a copy kept on this device, deleting only that copy is
        // offered first, and it leaves the server alone.
        contextActions(view, "Always Keep on This Device");
        QTRY_VERIFY(RemoteCache::isPinned(row));
        answerWith("Delete Local Copy", &seen);
        trash->trigger();
        QVERIFY2(seen.contains("default=Delete Local Copy"), qPrintable(seen.join(" | ")));
        QVERIFY(seen.contains("Delete from Nextcloud"));
        QVERIFY(!RemoteCache::isPinned(row));
        QVERIFY(RemoteCache::offlinePathFor(row).isEmpty());
        QCOMPARE(server.deletes.size(), 1);

        // Deleting on the server drops Trawlr's copy too.
        contextActions(view, "Always Keep on This Device");
        QTRY_VERIFY(RemoteCache::isPinned(row));
        answerWith("Delete from Nextcloud", &seen);
        trash->trigger();
        QTRY_COMPARE(server.deletes.size(), 2);
        QTRY_VERIFY(!RemoteCache::isPinned(row));

        // The server's reason reaches the user; so does a service too old to delete.
        server.deleteReply = {{"ok", false}, {"qid", 1}, {"error", "Nextcloud:/Videos/clip.mp4 is locked on the server"}};
        QStringList warning;
        answerWith("Delete from Nextcloud", &seen);
        trash->trigger();
        answerWith("OK", &warning);
        QTRY_VERIFY(warning.size() > 0);
        QVERIFY2(warning.last().contains("is locked on the server"), qPrintable(warning.join(" | ")));
        server.deleteReply = {{"ok", false}, {"error", "unknown op \"delete\""}};
        warning.clear();
        answerWith("Delete from Nextcloud", &seen);
        trash->trigger();
        answerWith("OK", &warning);
        QTRY_VERIFY(warning.size() > 0);
        QVERIFY2(warning.last().contains("too old"), qPrintable(warning.join(" | ")));
    }

    void remoteDeleteReadOnly()
    {
        RemoteServer server;
        server.statusRemotes = {QJsonObject{{"name", "Nextcloud"}, {"kind", "webdav"}, {"read_only", true}}};
        QVERIFY(server.start());
        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        view->selectOnly(0);
        win.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&win));
        view->setFocus();
        QTRY_VERIFY(view->hasFocus());
        QTest::qWait(100); // the status reply
        QStringList seen;
        answerWith("Delete from Nextcloud", &seen);
        for (QAction *a : win.findChildren<QAction *>())
            if (a->text().remove('&') == "Move to Trash")
                a->trigger();
        QVERIFY(!seen.isEmpty());
        QVERIFY2(!seen.contains("Delete from Nextcloud"), qPrintable(seen.join(" | ")));
        QVERIFY(seen.last().contains("read_only"));
        QTest::qWait(50);
        QVERIFY(server.deletes.isEmpty());
    }

    void remotePinCancelAndSettings()
    {
        RemoteServer server;
        QVERIFY(server.start());
        const auto complete = server.reply;
        server.reply = [](QLocalSocket *socket) { socket->write("{\"ok\":true,\"size\":8}\nabc"); };
        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        const Row row = *store->cached(0);
        view->selectOnly(0);
        contextActions(view, "Always Keep on This Device");
        QTRY_COMPARE(server.downloads.size(), 1);
        auto *progress = win.findChild<QProgressBar *>("downloadProgress");
        QVERIFY(progress && progress->accessibleName().contains("Saving offline"));
        QTRY_VERIFY(progress->value() > 0);
        RemoteDownloader duplicate;
        QSignalSpy failed(&duplicate, &RemoteDownloader::failed);
        duplicate.start(row, RemoteDownloader::Offline);
        QCOMPARE(failed.size(), 1);
        RemoteCache::refreshPinnedIndex();
        QCOMPARE(RemoteCache::offlineStats().files, 0);
        win.findChild<QPushButton *>("cancelDownload")->click();
        QVERIFY(!RemoteCache::isPinned(row));
        QVERIFY(QDir(m_dir.filePath("offline")).entryList(QDir::Files | QDir::Hidden).isEmpty());
        server.reply = complete;
        contextActions(view, "Always Keep on This Device");
        QTRY_VERIFY(RemoteCache::isPinned(row));
        OptionsDialog options({});
        auto *search = options.findChild<QLineEdit *>("settingsSearch");
        auto *clear = options.findChild<QPushButton *>("freeAllOffline");
        auto *label = options.findChild<QLabel *>("offlineUsage");
        QVERIFY(search && clear && label);
        options.showPage("Keyboard");
        search->setText("free all offline files");
        QCOMPARE(options.currentPage(), "General");
        QVERIFY(clear->isEnabled());
        QVERIFY(label->text().contains("1 file"));
        answerYes();
        clear->click();
        QVERIFY(!clear->isEnabled());
        QVERIFY(label->text().contains("0 files"));
        QVERIFY(!RemoteCache::isPinned(row));
        QCOMPARE(RemoteCache::offlineStats().files, 0);
    }

    void remoteOfflineIndexAndSafeDeletion()
    {
        Row file;
        file.remote = "Nextcloud";
        file.remotePath = "Videos/real.part";
        Row sibling = file;
        sibling.remotePath = "Videos2/unrelated";
        const QString root = m_dir.filePath("offline");
        for (const auto &path : {root + "/Nextcloud/" + file.remotePath, root + "/Nextcloud/" + sibling.remotePath,
                                 root + "/interrupted.part"}) {
            QVERIFY(QDir().mkpath(QFileInfo(path).path()));
            QFile copy(path);
            QVERIFY(copy.open(QIODevice::WriteOnly));
            QCOMPARE(copy.write("data"), 4);
        }
        RemoteCache::refreshPinnedIndex();
        QVERIFY(RemoteCache::isPinned(file));
        QVERIFY(RemoteCache::isPinned(sibling));
        QCOMPARE(RemoteCache::offlineStats().files, 2);
        Row folder = file;
        folder.isDir = true;
        folder.remotePath = "Videos/../Videos2";
        QVERIFY(!RemoteCache::freeSpace(folder));
        folder.remotePath = "Videos";
#ifdef Q_OS_UNIX
        const QString link = root + "/Nextcloud/Videos/link";
        QVERIFY(QFile::link(root + "/Nextcloud/Videos2", link));
        Row viaLink = file;
        viaLink.remotePath = "Videos/link/unrelated";
        QVERIFY(!RemoteCache::freeSpace(viaLink));
#endif
        QVERIFY(RemoteCache::freeSpace(folder));
        QVERIFY(!RemoteCache::hasPinnedUnder(folder));
        QVERIFY(!RemoteCache::isPinned(file));
        const QString untouched = RemoteCache::offlinePathFor(sibling);
        QVERIFY(QFile::exists(untouched));
#ifdef Q_OS_UNIX
        QVERIFY(QFile::remove(link));
#endif
        QVERIFY(QFile::remove(untouched));
        QVERIFY(RemoteCache::isPinned(sibling)); // Paint uses the index, never a stat.
        QVERIFY(RemoteCache::offlinePathFor(sibling).isEmpty());
        QVERIFY(!RemoteCache::isPinned(sibling));
    }

    void remoteCacheLimitAndPaths()
    {
        Row row;
        row.remote = "Nextcloud";
        row.size = 8;
        for (const auto &invalid : QStringList{"", "../clip", "a//b", "a/./b", "/clip", "D:/clip", "a\\b", QString("a") + QChar(0)}) {
            row.remotePath = invalid;
            QVERIFY(RemoteCache::pathFor(row).isEmpty());
        }
        row.remotePath = "clip";
        row.remote = "../outside";
        QVERIFY(RemoteCache::pathFor(row).isEmpty());
        row.remote = "Nextcloud";
        for (const QString &name : QStringList{"first", "second", "third"}) {
            row.remotePath = name;
            QFile file(RemoteCache::pathFor(row));
            QVERIFY(QDir().mkpath(QFileInfo(file).path()));
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(QByteArray(8, 'x')), 8);
            QVERIFY(file.setFileTime(QDateTime::fromSecsSinceEpoch(name == "first" ? 1000000 : 2000000), QFileDevice::FileAccessTime));
        }
        QCOMPARE(RemoteCache::usage().bytes, 24);
        row.remotePath = "first";
        QVERIFY(!RemoteCache::lookup(row).isEmpty());
        RemoteCache::trim(16, RemoteCache::pathFor(row));
        QCOMPARE(RemoteCache::usage().files, 2);
        RemoteCache::trim(8);
        QCOMPARE(RemoteCache::usage().files, 1);
        QVERIFY(!RemoteCache::lookup(row).isEmpty());

        OptionsDialog options({});
        auto *search = options.findChild<QLineEdit *>("settingsSearch");
        auto *limit = options.findChild<QSpinBox *>("remoteCacheMB");
        auto *clear = options.findChild<QPushButton *>("clearRemoteCache");
        QVERIFY(search && limit && clear);
        options.showPage("Keyboard");
        search->setText("remote cache");
        QCOMPARE(options.currentPage(), "General");
        QCOMPARE(limit->value(), 2048);
        limit->setValue(128);
        QVERIFY(options.apply());
        QCOMPARE(OptionsDialog::remoteCacheLimit(), 128 * 1024 * 1024);
        options.restorePageDefaults();
        QCOMPARE(limit->value(), 2048);
        QVERIFY(options.apply());
        clear->click();
        QCOMPARE(RemoteCache::usage().files, 0);
        QVERIFY(!clear->isEnabled());
    }

    void remoteStreamMediaAndFallback()
    {
        RemoteServer server;
        server.advertiseStream = true;
        QVERIFY(server.start());
        QList<QPair<QUrl, QString>> openedStreams;
        Platform::setStreamUrlHandlerForTest([&openedStreams](const QUrl &u, const QString &name) {
            openedStreams.append({u, name});
            return true;
        });
        struct Guard {
            ~Guard() { Platform::setStreamUrlHandlerForTest({}); }
        } resetHandler;

        // Local temp dir is NOT a network/FUSE mount.
        QVERIFY(!Platform::isNetworkOrFusePath(m_dir.path()));

        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        view->selectOnly(0);
        QTest::keyClick(view, Qt::Key_Return);
        QTRY_COMPARE(openedStreams.size(), 1);
        QCOMPARE(openedStreams.first().first, QUrl(server.streamUrl));
        QCOMPARE(openedStreams.first().second, QStringLiteral("clip.mp4"));
        QCOMPARE(server.streams.size(), 1);
        QVERIFY(server.downloads.isEmpty());
        QCOMPARE(RemoteCache::usage().files, 0);

        // If streaming fails on the daemon side, fall back cleanly to download-to-cache.
        server.streamFails = true;
        QTest::keyClick(view, Qt::Key_Return);
        QTRY_COMPARE(server.catcher.urls.size(), 1);
        QCOMPARE(server.streams.size(), 2);
        QCOMPARE(server.downloads.size(), 1);
        QCOMPARE(server.catcher.urls.first(), QUrl::fromLocalFile(m_dir.filePath("cache/Nextcloud/Videos/clip.mp4")));

        // Once cached locally, opening uses the local cache without hitting stream again.
        server.streamFails = false;
        QTest::keyClick(view, Qt::Key_Return);
        QCOMPARE(server.catcher.urls.size(), 2);
        QCOMPARE(server.streams.size(), 2);
    }

    void remoteOpenWithMenuAndFlow()
    {
        RemoteServer server;
        server.advertiseStream = true;
        auto localRow = server.row;
        write("mount/local.mp4", 8);
        const QString mountedPath = QDir::toNativeSeparators(tree() + "/mount/local.mp4");
        localRow["n"] = "local.mp4";
        localRow["rpath"] = "Videos/local.mp4";
        localRow["local"] = mountedPath;
        server.extraRows.append(localRow);
        server.extraRows.append(QJsonObject{{"remote", "Nextcloud"}, {"rpath", "Videos"}, {"n", "Videos"}, {"d", true}});
        QVERIFY(server.start());

        QStringList openedWith;
        bool shouldSucceed = true;
        Platform::setOpenWithHandlerForTest([&](const QString &path) {
            openedWith << QDir::toNativeSeparators(path);
            return shouldSucceed;
        });
        struct Guard {
            ~Guard() { Platform::setOpenWithHandlerForTest({}); }
        } resetHandler;

        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(2));

        const QString openWithLabel = QStringLiteral("Open With…");

        // Folder: no "Open With…" in context menu.
        view->selectOnly(2);
        QVERIFY(!contextActions(view).contains(openWithLabel));

        // Multi-selection: no "Open With…" in context menu.
        view->selectOnly(0);
        QTest::keyClick(view, Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(view->selection().count(), 2);
        QVERIFY(!contextActions(view).contains(openWithLabel));

        // Single remote file with a local/mounted copy: appears right below Open
        // and invokes Open With directly without downloading or streaming.
        view->selectOnly(1);
        const QStringList mountedActions = contextActions(view, openWithLabel);
        QVERIFY(mountedActions.contains(openWithLabel));
        QCOMPARE(mountedActions.indexOf(openWithLabel), mountedActions.indexOf(QStringLiteral("Open")) + 1);
        QTRY_COMPARE(openedWith.size(), 1);
        QCOMPARE(openedWith.first(), mountedPath);
        QVERIFY(server.downloads.isEmpty());
        QVERIFY(server.streams.isEmpty());

        // Single uncached remote-only file: downloads to cache, then invokes Open With.
        view->selectOnly(0);
        const QStringList remoteActions = contextActions(view, openWithLabel);
        QVERIFY(remoteActions.contains(openWithLabel));
        const QString expectedCached = QDir::toNativeSeparators(m_dir.filePath("cache/Nextcloud/Videos/clip.mp4"));
        QTRY_COMPARE(openedWith.size(), 2);
        QCOMPARE(openedWith.last(), expectedCached);
        QCOMPARE(server.downloads.size(), 1);
        QVERIFY(server.streams.isEmpty());

        // Failure reports an error in the status bar.
        shouldSucceed = false;
        contextActions(view, openWithLabel);
        QTRY_COMPARE(openedWith.size(), 3);
        QTRY_VERIFY(win.statusBar()->currentMessage().contains(QStringLiteral("Could not open")));
    }

    void zoomWithCtrlWheelAndKeys()
    {
        QSettings().setValue("view/zoomStep", 0);
        m_view->resetZoom();
        const int baseRowH = m_view->rowHeight();
        const int baseIcon = m_view->iconSize();
        QCOMPARE(m_view->zoomStep(), 0);

        // Ctrl+Wheel up zooms in and grows both preview size and row height.
        QWheelEvent wheelUp(QPointF(20, 20), QPointF(20, 20), QPoint(), QPoint(0, 120), Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(m_view->viewport(), &wheelUp);
        QCOMPARE(m_view->zoomStep(), 1);
        QVERIFY(m_view->iconSize() > baseIcon);
        QVERIFY(m_view->rowHeight() > baseRowH);

        // Another notch zooms further.
        QWheelEvent wheelUp2(QPointF(20, 20), QPointF(20, 20), QPoint(), QPoint(0, 240), Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(m_view->viewport(), &wheelUp2);
        QCOMPARE(m_view->zoomStep(), 3);
        const int step3Icon = m_view->iconSize();

        // Ctrl+Wheel down zooms back out one step.
        QWheelEvent wheelDown(QPointF(20, 20), QPointF(20, 20), QPoint(), QPoint(0, -120), Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(m_view->viewport(), &wheelDown);
        QCOMPARE(m_view->zoomStep(), 2);
        QVERIFY(m_view->iconSize() < step3Icon);

        // View menu Zoom In / Zoom Out / Reset Zoom (Ctrl+0) actions work.
        QAction *zoomInAct = action(QStringLiteral("Zoom In"));
        QAction *zoomOutAct = action(QStringLiteral("Zoom Out"));
        QAction *resetAct = action(QStringLiteral("Reset Zoom"));
        QVERIFY(zoomInAct && zoomOutAct && resetAct);
        zoomInAct->trigger();
        QCOMPARE(m_view->zoomStep(), 3);
        zoomOutAct->trigger();
        QCOMPARE(m_view->zoomStep(), 2);
        resetAct->trigger();
        QCOMPARE(m_view->zoomStep(), 0);
        QCOMPARE(m_view->iconSize(), baseIcon);
        QCOMPARE(m_view->rowHeight(), baseRowH);
    }

    void localAndRemoteThumbnails()
    {
        qputenv("TRAWLR_THUMB_CACHE_DIR", m_dir.filePath("thumbcache").toLocal8Bit());
        ThumbnailCache::instance()->clearMemory();

        // 1. Local PNG image generates a thumbnail asynchronously.
        QImage sample(64, 48, QImage::Format_RGB32);
        sample.fill(QColor(40, 180, 90));
        const QString imgPath = tree() + QStringLiteral("/sample_thumb.png");
        QVERIFY(sample.save(imgPath, "PNG"));
        const QFileInfo fi(imgPath);
        Row localRow;
        localRow.name = fi.fileName();
        localRow.dir = fi.absolutePath();
        localRow.size = fi.size();
        localRow.mtime = fi.lastModified().toSecsSinceEpoch();
        QVERIFY(ThumbnailCache::isPreviewable(localRow));
        ThumbnailCache::instance()->request(localRow, 1);
        QTRY_VERIFY(!ThumbnailCache::instance()->lookup(localRow).isNull());
        const QPixmap localPm = ThumbnailCache::instance()->lookup(localRow);
        QCOMPARE(localPm.size(), QSize(64, 48));

        // 2. Remote networked video thumbnail fetched via trawlrd op:"thumbnail".
        QByteArray pngBytes;
        {
            QBuffer buf(&pngBytes);
            QVERIFY(buf.open(QIODevice::WriteOnly));
            QImage vidFrame(160, 90, QImage::Format_RGB32);
            vidFrame.fill(QColor(200, 80, 40));
            QVERIFY(vidFrame.save(&buf, "PNG"));
        }
        RemoteServer server;
        server.thumbnailPng = pngBytes;
        QVERIFY(server.start());

        MainWindow win({});
        win.show();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        const Row remoteRow = *store->cached(0);
        QVERIFY(remoteRow.isRemote());
        QVERIFY(ThumbnailCache::isPreviewable(remoteRow));
        QTRY_VERIFY(!ThumbnailCache::instance()->lookup(remoteRow).isNull());
        QCOMPARE(ThumbnailCache::instance()->lookup(remoteRow).size(), QSize(160, 90));
        QVERIFY(!server.thumbnails.isEmpty());
        QCOMPARE(server.thumbnails.first()["remote"].toString(), QStringLiteral("Nextcloud"));
        QCOMPARE(server.thumbnails.first()["path"].toString(), QStringLiteral("Videos/clip.mp4"));
    }

    void hoverPreviewZoomAndVideoScrub()
    {
        qputenv("TRAWLR_THUMB_CACHE_DIR", m_dir.filePath("thumbcache-hover").toLocal8Bit());
        QSettings().setValue("view/hoverPreviewSize", HoverPreviewPopup::kDefaultPreviewPx);
        QSettings().setValue("view/zoomStep", 0);
        ThumbnailCache::instance()->clearMemory();

        QByteArray pngBytes;
        {
            QBuffer buf(&pngBytes);
            QVERIFY(buf.open(QIODevice::WriteOnly));
            QImage vidFrame(320, 180, QImage::Format_RGB32);
            vidFrame.fill(QColor(60, 140, 210));
            QVERIFY(vidFrame.save(&buf, "PNG"));
        }
        RemoteServer server;
        server.thumbnailPng = pngBytes;
        QVERIFY(server.start());

        MainWindow win({});
        win.show();
        auto *view = win.findChild<ResultsView *>();
        auto *store = win.findChild<ResultStore *>();
        QTRY_VERIFY(store->cached(0));
        QTRY_VERIFY(!ThumbnailCache::instance()->lookup(*store->cached(0)).isNull());

        const QRect hit = view->previewHitRect(0);
        QVERIFY(!hit.isEmpty());
        const QPoint iconCenter = hit.center();

        // Hover over the preview icon rect: popup appears after hover delay.
        auto sendMove = [view](const QPoint &pt) {
            QMouseEvent ev(QEvent::MouseMove, QPointF(pt), QPointF(view->viewport()->mapToGlobal(pt)), Qt::NoButton, Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(view->viewport(), &ev);
        };
        sendMove(iconCenter);
        QTRY_VERIFY(view->hoverPreview() && view->hoverPreview()->isVisible());
        HoverPreviewPopup *popup = view->hoverPreview();
        QVERIFY(popup->isVideo());
        QCOMPARE(popup->previewSize(), HoverPreviewPopup::kDefaultPreviewPx);
        QCOMPARE(view->zoomStep(), 0);

        // Ctrl+Wheel up resizes the hover preview popup without changing the list's zoomStep.
        QWheelEvent ctrlUp(QPointF(iconCenter), QPointF(iconCenter), QPoint(), QPoint(0, 120), Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(view->viewport(), &ctrlUp);
        QVERIFY(popup->previewSize() > HoverPreviewPopup::kDefaultPreviewPx);
        QCOMPARE(view->zoomStep(), 0);
        const int bigger = popup->previewSize();
        QCOMPARE(QSettings().value("view/hoverPreviewSize").toInt(), bigger);

        // Ctrl+Wheel down shrinks the hover preview popup back down.
        QWheelEvent ctrlDown(QPointF(iconCenter), QPointF(iconCenter), QPoint(), QPoint(0, -120), Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(view->viewport(), &ctrlDown);
        QCOMPARE(popup->previewSize(), HoverPreviewPopup::kDefaultPreviewPx);

        // Resize all the way to max (1920 px), then Reset Zoom (Ctrl+0) resets it.
        for (int i = 0; i < 12; ++i)
            QApplication::sendEvent(view->viewport(), &ctrlUp);
        QCOMPARE(popup->previewSize(), HoverPreviewPopup::kMaxPreviewPx);
        QCOMPARE(HoverPreviewPopup::kMaxPreviewPx, 1920);
        view->resetZoom();
        QCOMPARE(popup->previewSize(), HoverPreviewPopup::kDefaultPreviewPx);

        // Plain scroll wheel down/up while open on a video scrubs forward/backward.
        QCOMPARE(popup->scrubPosition(), 0.0);
        QWheelEvent scrubFwd(QPointF(iconCenter), QPointF(iconCenter), QPoint(), QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(view->viewport(), &scrubFwd);
        QVERIFY(popup->scrubPosition() > 0.0);
        const double pos1 = popup->scrubPosition();
        QApplication::sendEvent(view->viewport(), &scrubFwd);
        QVERIFY(popup->scrubPosition() > pos1);
        QWheelEvent scrubBack(QPointF(iconCenter), QPointF(iconCenter), QPoint(), QPoint(0, 120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(view->viewport(), &scrubBack);
        QVERIFY(popup->scrubPosition() <= pos1 + 0.01);

        // Moving the cursor off the preview rect hides the hover preview.
        sendMove(QPoint(hit.right() + 60, iconCenter.y()));
        QVERIFY(!popup->isVisible());
    }

    void cleanupTestCase()
    {
        delete m_win;
        if (m_daemon.state() != QProcess::NotRunning) {
            m_daemon.terminate();
            m_daemon.waitForFinished();
        }
    }
};

QTEST_MAIN(GuiTest)
#include "tst_gui.moc"
