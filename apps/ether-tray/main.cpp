// ether-tray — thin native shell for Ether: system tray, folder sync and a
// web engine view hosting the served web UI. Palette mark: coral -> magenta
// droplet on a warm dark tray icon.

#include "mainwindow.hpp"
#include "worker.hpp"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileSystemWatcher>
#include <QFormLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QProxyStyle>
#include <QPushButton>
#include <QSettings>
#include <QStyleHintReturn>
#include <QStyleOption>
#include <QSystemTrayIcon>
#include <QThread>
#include <QTimer>
#include <QUrl>

#include <ether/client/api.hpp>

#include <filesystem>
#include <memory>

#ifdef _WIN32
// windows.h first: dbghelp.h uses its types without including it.
#include <windows.h>

#include <dbghelp.h>

// No console on windows: crashes would just vanish — write a minidump next
// to the exe (symbolized by the shipped .pdb) before WER takes over.
LONG WINAPI write_crash_dump(EXCEPTION_POINTERS* info) {
    char exe_path[MAX_PATH];
    GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
    const std::filesystem::path dump = std::filesystem::path{exe_path}.replace_extension(".dmp");
    HANDLE file = CreateFileA(dump.string().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), info, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, MiniDumpNormal, &mei,
                          nullptr, nullptr);
        CloseHandle(file);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

namespace {

QIcon tray_icon(bool dot) {
    QPixmap pm{128, 128};
    pm.fill(Qt::transparent);
    QPainter painter{&pm};
    painter.setRenderHint(QPainter::Antialiasing);
    QLinearGradient grad{0, 0, 128, 128};
    grad.setColorAt(0.0, QColor("#E35336"));
    grad.setColorAt(0.55, QColor("#FF8340"));
    grad.setColorAt(1.0, QColor("#E3328A"));
    painter.setBrush(grad);
    painter.setPen(Qt::NoPen);
    painter.drawRoundedRect(4, 4, 120, 120, 28, 28);
    painter.setBrush(QColor("#FBF6F1"));
    QPainterPath drop;
    drop.moveTo(64, 26);
    drop.cubicTo(64, 26, 42, 54, 42, 72);
    drop.arcTo(QRectF(42, 60, 44, 44), 180, -180);
    drop.cubicTo(86, 54, 64, 26, 64, 26);
    painter.drawPath(drop);
    if (dot) {
        // Outstanding chats: a badge dot pinned to the icon's corner.
        painter.setBrush(QColor("#5BA85B"));
        painter.setPen(QPen{QColor("#FFFFFF"), 6});
        painter.drawEllipse(QPointF(108, 24), 22, 22);
    }
    painter.end();
    return QIcon{pm};
}

// Ether palette in QSS for the native chrome (dialogs and message boxes);
// everything inside the webview is styled by the web app itself.
constexpr const char* kPalette =
    // A tray app reads at arm's length: an explicit size beats the platform
    // default instead of relying on it.
    "QWidget { font-size: 14px; } "
    "QTreeWidget { background: #FFFFFF; border: 1px solid #F0E2D6;"
    "  border-radius: 10px; outline: none; }"
    "QTreeWidget::item { padding: 5px; }"
    "QTreeWidget::item:selected { background: #F5B673; color: #2D1C15; }"
    "QHeaderView::section { background: #FDFAF6; border: none; padding: 6px;"
    "  color: #8A7365; font-weight: 600; }"
    "QPushButton { background: #E35336; color: white; border: none; border-radius: 8px;"
    "  padding: 8px 14px; font-weight: 600; }"
    "QPushButton:hover { background: #C74126; }"
    "QPushButton#ghost { background: #FFFFFF; color: #2D1C15; border: 1px solid #F0E2D6; }"
    "QPushButton#ghost:hover { border-color: #FF8340; color: #C74126; }"
    "QPushButton:disabled { background: #D8CCC2; }"
    "QComboBox { background: #FFFFFF; color: #2D1C15; border: 1px solid #F0E2D6;"
    "  border-radius: 8px; padding: 7px 10px; }"
    "QComboBox:focus { border-color: #FF8340; }"
    "QComboBox::drop-down { border: none; width: 26px; }";

// The stock tooltip wake-up (platform default, ~0.7s on Linux) reads as
// laggy across a window of small buttons; only the delay changes here.
class SnappyTips final : public QProxyStyle {
  public:
    int styleHint(StyleHint hint, const QStyleOption* option = nullptr,
                  const QWidget* widget = nullptr,
                  QStyleHintReturn* return_data = nullptr) const override {
        if (hint == SH_ToolTip_WakeUpDelay) {
            return 250;
        }
        return QProxyStyle::styleHint(hint, option, widget, return_data);
    }
};

struct Connection {
    QString host{"127.0.0.1"};
    QString port{"8080"};
    bool tls{true}; // https/wss; self-signed LAN certs are pinned on trust
    QString token;
    QString username;
};

// Trust-on-first-use storage: the SHA-256 of the certificate captured at
// sign-in, keyed per server. Later connections verify against it.
QString pin_key(const Connection& conn) {
    return "pin." + conn.host + ":" + conn.port;
}

// Builds a client for conn. With a stored pin, verification means "this
// exact certificate" (the transport switches to pin matching); without one,
// the system trust store vouches for CA-signed servers at sign-in time.
std::unique_ptr<ether::client::api_client> make_api(const Connection& conn, QSettings& settings) {
    auto api = std::make_unique<ether::client::api_client>(conn.host.toStdString(),
                                                           conn.port.toStdString(), conn.tls, true);
    const QString pin = settings.value(pin_key(conn)).toString();
    if (!pin.isEmpty()) {
        api->set_pinned_cert(pin.toStdString());
    }
    return api;
}

// "host:port" or a full URL -> url with a scheme (bare hosts default to https,
// the LAN deployment norm).
QUrl normalize_server(QString text) {
    text = text.trimmed();
    if (!text.contains("://")) {
        text.prepend("https://");
    }
    return QUrl{text};
}

// Single instance: the first tray process claims a per-user local socket; a
// second launch connects, pokes the first one to surface its window, and
// exits before it ever reaches the sign-in dialog. The stale socket of a
// crashed instance is removed before listening.
QString instance_name() {
    QString user = qEnvironmentVariable("USER");
    if (user.isEmpty()) {
        user = qEnvironmentVariable("USERNAME");
    }
    return QStringLiteral("ether-tray-") + user;
}

// Asks the running instance to show its window. True when one answered.
bool poke_running_instance() {
    QLocalSocket probe;
    probe.connectToServer(instance_name());
    if (!probe.waitForConnected(300)) {
        return false;
    }
    probe.write("show\n");
    probe.waitForBytesWritten(300);
    return true;
}

// Claims the instance socket, or nullptr when another tray owns it (after
// that one has been poked to show).
std::unique_ptr<QLocalServer> claim_single_instance() {
    if (poke_running_instance()) {
        return nullptr;
    }
    QLocalServer::removeServer(instance_name()); // crashed instance's socket
    auto server = std::make_unique<QLocalServer>();
    if (!server->listen(instance_name())) {
        // Lost a race with a concurrently starting instance: let it show.
        (void)poke_running_instance();
        return nullptr;
    }
    return server;
}

bool sign_in(QWidget* parent, Connection& conn) {
    QSettings settings;
    // Fail closed for servers no one has vouched for: without a pin, the
    // stored token may only ride a certificate the system trust store
    // accepts (CA-signed, hostname-matched). An unreachable server leaves
    // the session alone — the dialog below is the retry.
    if (conn.tls && !conn.token.isEmpty() && settings.value(pin_key(conn)).toString().isEmpty()) {
        const auto probe = std::make_unique<ether::client::api_client>(
            conn.host.toStdString(), conn.port.toStdString(), true, true);
        if (!probe->ping()) {
            conn.token.clear();
            settings.remove("token");
        }
    }
    // Stored session first: no dialog when the token still works.
    if (!conn.token.isEmpty()) {
        try {
            auto api = make_api(conn, settings);
            api->set_token(conn.token.toStdString());
            if (api->token_valid()) {
                return true;
            }
        } catch (const std::exception&) {
            /* server unreachable: fall through to the dialog for a retry */
        }
    }
    QStringList servers = settings.value("servers").toStringList();
    if (servers.isEmpty()) {
        servers << "https://127.0.0.1:8080";
    }
    QDialog dialog{parent};
    dialog.setWindowTitle(QApplication::tr("Ether — sign in"));
    auto* form = new QFormLayout{&dialog};
    auto* server = new QComboBox{&dialog};
    server->setEditable(true);
    server->addItems(servers);
    auto* username = new QLineEdit{conn.username, &dialog};
    auto* password = new QLineEdit{&dialog};
    password->setEchoMode(QLineEdit::Password);
    form->addRow(QApplication::tr("Server"), server);
    form->addRow(QApplication::tr("Username"), username);
    form->addRow(QApplication::tr("Password"), password);
    auto* status = new QLabel{&dialog};
    form->addRow(status);
    auto* buttons = new QDialogButtonBox{QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog};
    form->addRow(buttons);
    // Sign-in only: accounts are made on the web, not here.
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    while (dialog.exec() == QDialog::Accepted) {
        const QUrl url = normalize_server(server->currentText());
        if (!url.isValid() || url.host().isEmpty()) {
            status->setText(
                QApplication::tr("Enter the server URL, e.g. https://192.168.1.10:8080"));
            continue;
        }
        conn.tls = url.scheme() != "http";
        conn.host = url.host();
        conn.port = QString::number(url.port(conn.tls ? 443 : 80));
        auto api = make_api(conn, settings);
        // A certificate the system trust store vouches for (CA-signed,
        // hostname-matched) needs no manual pin — pinning it would only
        // break on certificate renewal. Only untrusted (self-signed)
        // certificates get the fingerprint flow, so one probe dials with
        // verification off to read it while a second verifies like a
        // browser would.
        bool pin_needed = conn.tls && settings.value(pin_key(conn)).toString().isEmpty();
        if (pin_needed) {
            const auto raw = std::make_unique<ether::client::api_client>(
                conn.host.toStdString(), conn.port.toStdString(), true, false);
            const std::string served = raw->ping() ? raw->fingerprint() : std::string{};
            const auto verifier = std::make_unique<ether::client::api_client>(
                conn.host.toStdString(), conn.port.toStdString(), true, true);
            if (!served.empty() && verifier->ping()) {
                pin_needed = false; // system-trusted: nothing to prompt, nothing to pin
            } else {
                // Fingerprint before credentials, so a present attacker
                // harvests nothing and cannot pin their own key.
                QString fingerprint;
                for (std::size_t i = 0; i + 1 < served.size(); i += 2) {
                    if (!fingerprint.isEmpty()) {
                        fingerprint += QLatin1Char(':');
                    }
                    fingerprint += QString::fromStdString(served.substr(i, 2));
                }
                const auto trust = QMessageBox::question(
                    &dialog, QApplication::tr("Trust this server?"),
                    fingerprint.isEmpty()
                        ? QApplication::tr("First connection to %1 — the server did not "
                                           "present a certificate. Continue?")
                              .arg(conn.host + QLatin1Char(':') + conn.port)
                        : QApplication::tr("First connection to %1.\n\n"
                                           "Certificate SHA-256:\n%2\n\n"
                                           "Trust it and sign in? Later connections refuse "
                                           "anything but this exact certificate.")
                              .arg(conn.host + QLatin1Char(':') + conn.port, fingerprint),
                    QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
                if (trust != QMessageBox::Yes) {
                    pin_needed = false; // declined: nothing stored
                    continue;           // back to the form; nothing was sent but the probe
                }
                if (!served.empty()) {
                    settings.setValue(pin_key(conn), QString::fromStdString(served));
                    api = make_api(conn, settings); // rebuild with the pin active
                }
            }
        }
        try {
            api->login(username->text().toStdString(), password->text().toStdString());
            conn.token = QString::fromStdString(api->token());
            conn.username = QString::fromStdString(api->username());
            // Capture the served certificate once (TOFU) for untrusted
            // servers only; later connections refuse anything but this exact
            // certificate. System-trusted ones keep no pin, so certificate
            // renewals never lock the user out.
            const std::string fingerprint = api->fingerprint();
            if (conn.tls && pin_needed && !fingerprint.empty()) {
                settings.setValue(pin_key(conn), QString::fromStdString(fingerprint));
            }
            // Remember the server in the recents list (most recent first).
            const QString chosen = url.toString(QUrl::RemovePath | QUrl::RemoveQuery);
            servers.removeAll(chosen);
            servers.prepend(chosen);
            while (servers.size() > 8) {
                servers.removeLast();
            }
            settings.setValue("servers", servers);
            return true;
        } catch (const std::exception& err) {
            status->setText(QString::fromLocal8Bit(err.what()));
        }
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    SetUnhandledExceptionFilter(write_crash_dump);
#endif
    // WebEngine hard requirement: shared GL contexts must be set up before
    // the application object exists.
    QApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QApplication::setApplicationName("ether-tray");
    QApplication::setOrganizationName("ether");
    // Mark every signed-into plain-HTTP server as a secure context before
    // Chromium locks the flags (mic/cam in the hosted web UI needs it).
    {
        const QSettings settings;
        QStringList origins;
        const QStringList servers = settings.value("servers").toStringList();
        for (const QString& entry : servers) {
            const QUrl url = normalize_server(entry);
            if (url.scheme() == "http" && !url.host().isEmpty()) {
                origins << QStringLiteral("http://%1:%2")
                               .arg(url.host(), QString::number(url.port(80)));
            }
        }
        if (!origins.isEmpty()) {
            // Append rather than clobber: other Chromium flags may already be
            // set for this process (deployed wrapper scripts, debugging).
            const QByteArray flags =
                qgetenv("QTWEBENGINE_CHROMIUM_FLAGS") +
                QStringLiteral(" --unsafely-treat-insecure-origin-as-secure=%1")
                    .arg(origins.join(u','))
                    .toUtf8();
            qputenv("QTWEBENGINE_CHROMIUM_FLAGS", flags);
        }
    }
    QApplication app{argc, argv};
    QApplication::setQuitOnLastWindowClosed(false);
    QApplication::setWindowIcon(tray_icon(false));
    app.setStyle(new SnappyTips);
    app.setStyleSheet(kPalette);

    // One tray per user: a second launch hands over to the running one (and
    // makes it show the window) instead of stacking tray icons and sync
    // workers on the same folders. Claims before sign-in, so the second
    // instance never even shows the dialog.
    auto instance_server = claim_single_instance();
    if (instance_server == nullptr) {
        return 0;
    }

    QSettings settings;
    Connection conn;
    conn.host = settings.value("host", "127.0.0.1").toString();
    conn.port = settings.value("port", "8080").toString();
    conn.tls = settings.value("tls", true).toBool();
    conn.token = settings.value("token").toString();
    conn.username = settings.value("username").toString();
    if (!sign_in(nullptr, conn)) {
        return 0;
    }
    settings.setValue("host", conn.host);
    settings.setValue("port", conn.port);
    settings.setValue("tls", conn.tls);
    settings.setValue("token", conn.token);
    settings.setValue("username", conn.username);
    // The settings file holds a live session token; keep it owner-only.
    QFile settings_file{settings.fileName()};
    settings_file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);

    // worker thread
    auto* thread = new QThread{&app};
    auto* worker = new SyncWorker{conn.host, conn.port, conn.token, conn.tls,
                                  settings.value(pin_key(conn)).toString()};
    worker->moveToThread(thread);
    QObject::connect(thread, &QThread::finished, worker, &QObject::deleteLater);
    // The timers travel with the worker; starting them must wait for its thread.
    QObject::connect(thread, &QThread::started, worker, &SyncWorker::init);
    thread->start();

    // inotify-backed push trigger: changes in bound folder roots debounce
    // into one early pass on the worker; the periodic ticker stays primary
    // because nested folders are not watched
    QFileSystemWatcher watcher{&app};
    QObject::connect(&watcher, &QFileSystemWatcher::directoryChanged,
                     [&](const QString&) { QMetaObject::invokeMethod(worker, "watch_event"); });
    auto rebind_watches = [&]() {
        QStringList paths;
        settings.beginGroup("bindings");
        for (const QString& id : settings.childGroups()) {
            paths.append(settings.value(id + "/folder").toString());
        }
        settings.endGroup();
        watcher.removePaths(watcher.directories());
        if (!paths.isEmpty()) {
            watcher.addPaths(paths);
        }
    };
    // Context object (qApp): the lambda runs on the GUI thread, not on the
    // emitting worker thread — QSettings and the watcher are not reentrant.
    QObject::connect(worker, &SyncWorker::bindings_changed, qApp, [&](const QJsonObject& state) {
        // Bound folders carry the server's current space names, so a rename
        // in the web UI is stored here too and an offline start shows it.
        for (const auto& value : state["bindings"].toArray()) {
            const QJsonObject binding = value.toObject();
            settings.setValue("bindings/" + binding["space_id"].toString() + "/name",
                              binding["space_name"].toString());
        }
        rebind_watches();
    });

    const QUrl base = normalize_server(
        QString("%1://%2:%3").arg(conn.tls ? "https" : "http", conn.host, conn.port));
    MainWindow window{base, conn.username, conn.token, worker};
    // Chat and calls initialize on the vault unlock: ask for it at startup
    // (accounts with a chat key only) so incoming rings are not missed.
    window.maybe_prompt_chat_unlock();
    QObject::connect(&window, &MainWindow::notifications_pending, worker,
                     &SyncWorker::poll_notifications, Qt::QueuedConnection);
    // A second launch's poke: bring the existing window up, same as a tray
    // click. Connections made before this handler exists sit in the server's
    // pending queue and are delivered here.
    QObject::connect(instance_server.get(), &QLocalServer::newConnection, [&]() {
        while (QLocalSocket* socket = instance_server->nextPendingConnection()) {
            socket->deleteLater(); // the "show\n" payload carries nothing to read
            window.show();
            window.raise();
            window.activateWindow();
        }
    });

    QSystemTrayIcon tray{tray_icon(false)};
    QMenu menu;

    // Ether notifications become desktop toasts; clicking one opens the app
    // at the notification's link and consumes it (worker deletes it). Unread
    // chat messages also pin a badge dot onto the tray icon.
    QString pending_link;
    int unread_chats = 0;
    const auto update_dot = [&tray, &unread_chats]() { tray.setIcon(tray_icon(unread_chats > 0)); };
    QObject::connect(
        worker, &SyncWorker::notify_arrived, &tray,
        [&tray, &pending_link](const QString& title, const QString& body, const QString& link) {
            pending_link = link;
            tray.showMessage(title, body, QSystemTrayIcon::Information, 8000);
        });
    QObject::connect(worker, &SyncWorker::unread_chats, &tray,
                     [&unread_chats, &update_dot](int count) {
                         if (count != unread_chats) {
                             unread_chats = count;
                             update_dot();
                         }
                     });
    QObject::connect(&tray, &QSystemTrayIcon::messageClicked, [&]() {
        if (pending_link.isEmpty())
            return;
        const QString link = pending_link;
        pending_link.clear();
        window.navigate_to(link);
    });

    // The window starts hidden; showEvent flips the label when --show or a
    // first run opens it.
    auto* show_action = menu.addAction(QApplication::tr("Show Ether"));
    QObject::connect(show_action, &QAction::triggered, [&]() {
        if (window.isVisible()) {
            window.hide();
            return;
        }
        window.show();
        window.raise();
        window.activateWindow();
    });
    QObject::connect(&window, &MainWindow::visibility_changed, show_action,
                     [show_action](bool visible) {
                         show_action->setText(visible ? QApplication::tr("Hide Ether")
                                                      : QApplication::tr("Show Ether"));
                     });
    auto* pause_action = menu.addAction(QApplication::tr("Pause syncing"));
    pause_action->setCheckable(true);
    menu.addSeparator();

    // bindings persistence: settings group "bindings/<space_id>/{name,folder}"
    auto load_bindings = [&]() {
        settings.beginGroup("bindings");
        const QStringList ids = settings.childGroups();
        for (const QString& id : ids) {
            settings.beginGroup(id);
            const QString name = settings.value("name").toString();
            const QString folder = settings.value("folder").toString();
            const QString direction = settings.value("direction").toString();
            settings.endGroup();
            if (name.isEmpty() || folder.isEmpty()) {
                continue;
            }
            QMetaObject::invokeMethod(worker, "bind_folder", Q_ARG(QString, id),
                                      Q_ARG(QString, name), Q_ARG(QString, folder),
                                      Q_ARG(QString, direction));
        }
        settings.endGroup();
    };
    auto save_binding = [&](const QString& space_id, const QString& name, const QString& folder,
                            const QString& direction) {
        settings.beginGroup("bindings");
        settings.beginGroup(space_id);
        settings.setValue("name", name);
        settings.setValue("folder", folder);
        settings.setValue("direction", direction);
        settings.endGroup();
        settings.endGroup();
    };
    auto drop_binding = [&](const QString& space_id) {
        settings.beginGroup("bindings");
        settings.remove(space_id);
        settings.endGroup();
    };

    // Spaces are bound through the sync folders dialog; the menu stays lean.
    auto* sync_dialog_action = menu.addAction(QApplication::tr("Sync folders…"));
    QObject::connect(sync_dialog_action, &QAction::triggered, [&]() { window.open_sync_dialog(); });

    // Out-of-date notice: a single toast when this build is older than the
    // connected server's. No auto-update — the operator upgrades the tray.
    QObject::connect(worker, &SyncWorker::update_available, &tray, [&tray](const QString& server) {
        tray.showMessage(QApplication::tr("Ether tray is out of date"),
                         QApplication::tr("This tray is %1, the server runs "
                                          "%2 — update the tray.")
                             .arg(QLatin1String(ETHER_VERSION), server),
                         QSystemTrayIcon::Warning, 10000);
    });

    auto* chat_action = menu.addAction(QApplication::tr("Chat"));
    QObject::connect(chat_action, &QAction::triggered, [&]() { window.open_chat_dialog(); });
    auto* notes_action = menu.addAction(QApplication::tr("Notes"));
    QObject::connect(notes_action, &QAction::triggered, [&]() { window.open_notes_dialog(); });
    auto* contacts_action = menu.addAction(QApplication::tr("Contacts…"));
    QObject::connect(contacts_action, &QAction::triggered,
                     [&]() { window.open_contacts_dialog(); });
    auto* vault_action = menu.addAction(QApplication::tr("Vault…"));
    QObject::connect(vault_action, &QAction::triggered, [&]() { window.open_vault_dialog(); });

    auto* sign_out = menu.addAction(QApplication::tr("Sign out and quit"));
    QObject::connect(sign_out, &QAction::triggered, [&]() {
        // Tell the server too, or the session lives out its 7-day TTL.
        try {
            auto api = make_api(conn, settings);
            api->set_token(conn.token.toStdString());
            api->logout();
        } catch (const std::exception&) {
            // best effort: dropping the local token is the critical part
        }
        settings.remove("token");
        QApplication::quit();
    });
    auto* quit = menu.addAction(QApplication::tr("Quit"));
    QObject::connect(quit, &QAction::triggered, &QApplication::quit);

    QObject::connect(worker, &SyncWorker::auth_failed, qApp, [&]() {
        settings.remove("token");
        QMessageBox::warning(nullptr, QApplication::tr("Ether"),
                             QApplication::tr("Session expired — sign in again."));
        QApplication::quit();
    });

    QObject::connect(
        &tray, &QSystemTrayIcon::activated, [&](QSystemTrayIcon::ActivationReason why) {
            if (why == QSystemTrayIcon::Trigger || why == QSystemTrayIcon::DoubleClick) {
                window.show();
                window.raise();
                window.activateWindow();
            }
        });

    // window <-> worker <-> tray wiring
    QObject::connect(&window, &MainWindow::bind_requested,
                     [&](const QString& id, const QString& name, const QString& folder,
                         const QString& direction) {
                         save_binding(id, name, folder, direction);
                         QMetaObject::invokeMethod(worker, "bind_folder", Q_ARG(QString, id),
                                                   Q_ARG(QString, name), Q_ARG(QString, folder),
                                                   Q_ARG(QString, direction));
                     });
    QObject::connect(&window, &MainWindow::unbind_requested, [&](const QString& id) {
        drop_binding(id);
        QMetaObject::invokeMethod(worker, "unbind_folder", Q_ARG(QString, id));
    });
    QObject::connect(&window, &MainWindow::sync_now_requested,
                     [&]() { QMetaObject::invokeMethod(worker, "sync_all"); });
    QObject::connect(&window, &MainWindow::pause_toggled, [&](bool paused) {
        pause_action->setChecked(paused);
        QMetaObject::invokeMethod(worker, "set_paused", Q_ARG(bool, paused));
    });
    QObject::connect(pause_action, &QAction::toggled, [&](bool paused) {
        pause_action->setText(paused ? QApplication::tr("Resume syncing")
                                     : QApplication::tr("Pause syncing"));
        QMetaObject::invokeMethod(worker, "set_paused", Q_ARG(bool, paused));
    });

    tray.setContextMenu(&menu);
    tray.setToolTip(QApplication::tr("Ether — %1").arg(conn.username));
    tray.show();

    load_bindings();
    rebind_watches();

    // start in the tray; the webview opens only when asked (--show, tray
    // click, menu) — never on its own at launch
    const bool want_window = (argc > 1 && qstrcmp(argv[1], "--show") == 0);
    if (want_window) {
        window.show();
    }
    if (qEnvironmentVariableIsSet("ETHER_TRAY_SNAPSHOT")) {
        QTimer::singleShot(3000, [&window]() {
            window.show();
            window.grab().save(qEnvironmentVariable("ETHER_TRAY_SNAPSHOT"));
            QApplication::quit();
        });
    }
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        QMessageBox::warning(nullptr, QApplication::tr("Ether"),
                             QApplication::tr("No system tray detected; running detached."));
    }

    const int rc = QApplication::exec();
    thread->quit();
    thread->wait();
    return rc;
}
