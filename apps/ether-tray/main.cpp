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
#include <QFileDialog>
#include <QFileSystemWatcher>
#include <QFormLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QSettings>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <utility>
#include <vector>

#include <ether/client/api.hpp>

#include <filesystem>
#include <memory>

namespace {

QIcon tray_icon() {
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
    painter.end();
    return QIcon{pm};
}

// Ether palette in QSS for the native chrome (dialogs and message boxes);
// everything inside the webview is styled by the web app itself.
constexpr const char* kPalette =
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
    "QComboBox { background: #FFFFFF; border: 1px solid #F0E2D6; border-radius: 8px;"
    "  padding: 7px 10px; }";

struct Connection {
    QString host{"127.0.0.1"};
    QString port{"8080"};
    bool tls{true}; // https/wss; self-signed LAN certs are accepted
    QString token;
    QString username;
};

// "host:port" or a full URL -> url with a scheme (bare hosts default to https,
// the LAN deployment norm).
QUrl normalize_server(QString text) {
    text = text.trimmed();
    if (!text.contains("://")) {
        text.prepend("https://");
    }
    return QUrl{text};
}

bool sign_in(QWidget* parent, Connection& conn) {
    // Stored session first: no dialog when the token still works.
    if (!conn.token.isEmpty()) {
        try {
            ether::client::api_client api{conn.host.toStdString(), conn.port.toStdString(),
                                          conn.tls, false};
            api.set_token(conn.token.toStdString());
            if (api.token_valid()) {
                return true;
            }
        } catch (const std::exception&) {
            /* server unreachable: fall through to the dialog for a retry */
        }
    }
    QSettings settings;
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
        auto api = std::make_unique<ether::client::api_client>(
            conn.host.toStdString(), conn.port.toStdString(), conn.tls, false);
        try {
            api->register_account(username->text().toStdString(), password->text().toStdString());
            api->login(username->text().toStdString(), password->text().toStdString());
            conn.token = QString::fromStdString(api->token());
            conn.username = QString::fromStdString(api->username());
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
    // WebEngine hard requirement: shared GL contexts must be set up before
    // the application object exists.
    QApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QApplication app{argc, argv};
    QApplication::setApplicationName("ether-tray");
    QApplication::setOrganizationName("ether");
    QApplication::setQuitOnLastWindowClosed(false);
    QApplication::setWindowIcon(tray_icon());
    app.setStyleSheet(kPalette);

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

    // worker thread
    auto* thread = new QThread{&app};
    auto* worker = new SyncWorker{conn.host, conn.port, conn.token, conn.tls};
    worker->moveToThread(thread);
    QObject::connect(thread, &QThread::finished, worker, &QObject::deleteLater);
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
    QObject::connect(worker, &SyncWorker::bindings_changed,
                     [&](const QJsonObject&) { rebind_watches(); });

    const QUrl base = normalize_server(
        QString("%1://%2:%3").arg(conn.tls ? "https" : "http", conn.host, conn.port));
    MainWindow window{base, conn.username, conn.token, worker};

    QSystemTrayIcon tray{tray_icon()};
    QMenu menu;
    auto* open_action = menu.addAction(QApplication::tr("Open Ether…"));
    QObject::connect(open_action, &QAction::triggered, [&]() {
        window.show();
        window.raise();
        window.activateWindow();
    });
    auto* status_action = menu.addAction(QApplication::tr("Starting…"));
    status_action->setEnabled(false);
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
            settings.endGroup();
            if (name.isEmpty() || folder.isEmpty()) {
                continue;
            }
            QMetaObject::invokeMethod(worker, "bind_folder", Q_ARG(QString, id),
                                      Q_ARG(QString, name), Q_ARG(QString, folder));
        }
        settings.endGroup();
    };
    auto save_binding = [&](const QString& space_id, const QString& name, const QString& folder) {
        settings.beginGroup("bindings");
        settings.beginGroup(space_id);
        settings.setValue("name", name);
        settings.setValue("folder", folder);
        settings.endGroup();
        settings.endGroup();
    };
    auto drop_binding = [&](const QString& space_id) {
        settings.beginGroup("bindings");
        settings.remove(space_id);
        settings.endGroup();
    };

    // spaces submenu, rebuilt from a cache the worker refreshes — a
    // synchronous list_spaces() in aboutToShow froze the menu on a dead
    // server for as long as the connect timeout allowed.
    auto* spaces_menu = menu.addMenu(QApplication::tr("Spaces"));
    std::vector<std::pair<QString, QString>> spaces_cache;
    auto rebuild_spaces = [&]() {
        spaces_menu->clear();
        QMetaObject::invokeMethod(worker, "refresh_spaces");
        try {
            for (const auto& [id, name] : spaces_cache) {
                auto* sub = spaces_menu->addMenu(name);
                auto* pick = sub->addAction(QApplication::tr("Choose folder…"));
                QObject::connect(pick, &QAction::triggered, [&, id, name]() {
                    const QString folder = QFileDialog::getExistingDirectory(
                        nullptr, QApplication::tr("Sync “%1” with folder").arg(name),
                        QStandardPaths::writableLocation(QStandardPaths::HomeLocation));
                    if (folder.isEmpty()) {
                        return;
                    }
                    save_binding(id, name, folder);
                    QMetaObject::invokeMethod(worker, "bind_folder", Q_ARG(QString, id),
                                              Q_ARG(QString, name), Q_ARG(QString, folder));
                });
                auto* remove = sub->addAction(QApplication::tr("Stop syncing this space"));
                QObject::connect(remove, &QAction::triggered, [&, id]() {
                    drop_binding(id);
                    QMetaObject::invokeMethod(worker, "unbind_folder", Q_ARG(QString, id));
                });
            }
            if (spaces_menu->isEmpty()) {
                spaces_menu->addAction(QApplication::tr("No spaces yet"))->setEnabled(false);
            }
        } catch (const std::exception&) {
            spaces_menu->addAction(QApplication::tr("Could not list spaces"))->setEnabled(false);
        }
    };
    QObject::connect(worker, &SyncWorker::spaces_ready, [&](const QJsonArray& spaces) {
        spaces_cache.clear();
        for (const auto& value : spaces) {
            const QJsonObject space = value.toObject();
            spaces_cache.emplace_back(space["id"].toString(), space["name"].toString());
        }
    });
    spaces_menu->connect(spaces_menu, &QMenu::aboutToShow, [&]() { rebuild_spaces(); });

    auto* sync_now = menu.addAction(QApplication::tr("Sync now"));
    QObject::connect(sync_now, &QAction::triggered,
                     [&]() { QMetaObject::invokeMethod(worker, "sync_all"); });
    auto* sync_dialog_action = menu.addAction(QApplication::tr("Sync folders…"));
    QObject::connect(sync_dialog_action, &QAction::triggered, [&]() { window.open_sync_dialog(); });

    auto* sign_out = menu.addAction(QApplication::tr("Sign out and quit"));
    QObject::connect(sign_out, &QAction::triggered, [&]() {
        settings.remove("token");
        QApplication::quit();
    });
    auto* quit = menu.addAction(QApplication::tr("Quit"));
    QObject::connect(quit, &QAction::triggered, &QApplication::quit);

    QObject::connect(worker, &SyncWorker::status,
                     [&](const QString& line) { status_action->setText(line); });
    QObject::connect(worker, &SyncWorker::auth_failed, [&]() {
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
                     [&](const QString& id, const QString& name, const QString& folder) {
                         save_binding(id, name, folder);
                         QMetaObject::invokeMethod(worker, "bind_folder", Q_ARG(QString, id),
                                                   Q_ARG(QString, name), Q_ARG(QString, folder));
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

    // open the webview window when asked (or first run: nothing bound yet)
    const bool want_window = (argc > 1 && qstrcmp(argv[1], "--show") == 0);
    settings.beginGroup("bindings");
    const bool first_run = settings.childGroups().isEmpty();
    settings.endGroup();
    if (want_window || first_run) {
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
