#include "mainwindow.hpp"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSslCertificate>
#include <QSslError>

#include "chat_dialog.hpp"
#include "sync_dialog.hpp"
#include "vault_dialog.hpp"
#include "worker.hpp"

#include <QWebEngineCertificateError>
#include <QWebEnginePage>
#include <QWebEngineProfile>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWebEngineView>

namespace {

// etherd's LAN default is a self-signed certificate; the sync client already
// accepts it (verify=false), so the shell's webview does too. The signal
// delivers a const error whose accept is non-const; the emitter's object is
// not actually const.
// The webview accepts a self-signed certificate only when it matches the
// pin stored at sign-in — blanket-accepting every overridable error would
// also welcome expired and hostname-mismatch certificates.
void accept_self_signed(const QWebEngineCertificateError& error, const QString& pin) {
    if (!error.isOverridable()) {
        return;
    }
    const QList<QSslCertificate> chain = error.certificateChain();
    if (pin.isEmpty() || chain.isEmpty()) {
        return; // no pin yet, or no chain to check it against: refuse
    }
    const QString digest =
        QString::fromLatin1(chain.first().digest(QCryptographicHash::Sha256).toHex());
    if (digest == pin) {
        const_cast<QWebEngineCertificateError&>(error).acceptCertificate();
    }
}

} // namespace

MainWindow::MainWindow(const QUrl& server, const QString& username, const QString& token,
                       SyncWorker* worker, QWidget* parent)
    : QMainWindow{parent}, server_{server}, username_{username}, token_{token}, worker_{worker} {
    setWindowTitle(tr("Ether — %1").arg(username_));
    resize(1180, 760);

    // The pin is captured BY VALUE: the certificate error fires long after
    // this constructor returned, and a settings reference would dangle.
    const QSettings settings;
    const QString pin =
        settings
            .value("pin." + server_.host() + ":" +
                   QString::number(server_.port(server_.scheme() == "https" ? 443 : 80)))
            .toString();
    view_ = new QWebEngineView{this};
    connect(view_->page(), &QWebEnginePage::certificateError, this,
            [pin](const QWebEngineCertificateError& error) { accept_self_signed(error, pin); });
    connect(view_, &QWebEngineView::titleChanged, this, [this](const QString& title) {
        setWindowTitle(title.isEmpty() ? tr("Ether — %1").arg(username_) : title);
    });
    // Server push: chat pings refresh the chat dialog, notification pings
    // wake the worker's toast poll. REST pins the server; refresh-only pings
    // need no second trust decision on the socket.
    events_retry_.setSingleShot(true);
    connect(&events_retry_, &QTimer::timeout, this, [this]() { connect_events(); });
    connect(&events_, &QWebSocket::textMessageReceived, this, [this](const QString& text) {
        const auto doc = QJsonDocument::fromJson(text.toUtf8()).object();
        if (doc.value(QStringLiteral("chat")).toBool() && chat_dialog_ != nullptr) {
            chat_dialog_->push_refresh();
        }
        if (doc.value(QStringLiteral("notif")).toBool()) {
            emit notifications_pending();
        }
    });
    connect(&events_, &QWebSocket::disconnected, this, [this]() { events_retry_.start(3000); });
    connect_events();
    connect(view_, &QWebEngineView::loadStarted, this, [this]() { page_loaded_ = false; });
    connect(view_, &QWebEngineView::loadFinished, this, [this](bool ok) {
        page_loaded_ = ok && !page_loaded_; // loadStarted already cleared it
    });
    // The tray's session rides into the webview: a creation-time script seeds
    // the web app's localStorage token before its scripts run, so the page
    // boots signed in as the tray account (no second login).
    QWebEngineScript sso;
    sso.setName(QStringLiteral("ether-tray-sso"));
    sso.setInjectionPoint(QWebEngineScript::InjectionPoint::DocumentCreation);
    sso.setWorldId(QWebEngineScript::MainWorld);
    sso.setRunsOnSubFrames(false);
    QString escaped = token_;
    escaped.replace('\\', "\\\\").replace('\'', "\\'");
    sso.setSourceCode(QStringLiteral("try { localStorage.setItem('ether.token', '%1'); "
                                     "localStorage.removeItem('ether.user'); } catch (e) {}")
                          .arg(escaped));
    view_->page()->profile()->scripts()->insert(sso);
    setCentralWidget(view_);
    view_->load(server_);

    // Created once so live binding state persists between opens.
    const int port = server_.port(server_.scheme() == "https" ? 443 : 80);
    sync_dialog_ = new SyncDialog{server_.host(), QString::number(port), token_,
                                  server_.scheme() == "https", this};
    // Pass-level status updates: refresh the dialog only, never the watches.
    connect(worker_, &SyncWorker::state_changed, sync_dialog_, &SyncDialog::refresh_bindings);
    connect(worker_, &SyncWorker::bindings_changed, sync_dialog_, &SyncDialog::refresh_bindings);
    connect(sync_dialog_, &SyncDialog::bind_requested, this, &MainWindow::bind_requested);
    connect(sync_dialog_, &SyncDialog::unbind_requested, this, &MainWindow::unbind_requested);
    connect(sync_dialog_, &SyncDialog::sync_now_requested, this, &MainWindow::sync_now_requested);
    connect(sync_dialog_, &SyncDialog::pause_toggled, this, &MainWindow::pause_toggled);
}

void MainWindow::open_sync_dialog() {
    sync_dialog_->show();
    sync_dialog_->raise();
    sync_dialog_->activateWindow();
}

// The vault dialog talks to the server on its own client: the worker's client
// lives on the worker thread, and this dialog runs on the GUI thread.
void MainWindow::open_vault_dialog() {
    if (vault_dialog_ == nullptr) {
        const int port = server_.port(server_.scheme() == "https" ? 443 : 80);
        vault_api_ = std::make_unique<ether::client::api_client>(
            server_.host().toStdString(), QString::number(port).toStdString(),
            server_.scheme() == "https", false);
        vault_api_->set_token(token_.toStdString());
        const QSettings settings;
        const QString pin =
            settings.value(QStringLiteral("pin.") + server_.host() + ":" + QString::number(port))
                .toString();
        if (!pin.isEmpty()) {
            vault_api_->set_pinned_cert(pin.toStdString());
        }
        vault_dialog_ = new VaultDialog{*vault_api_, username_, this};
    }
    vault_dialog_->show();
    vault_dialog_->raise();
    vault_dialog_->activateWindow();
}

// Chat needs its own client for the same reason the vault dialog does: the
// worker's client lives on the worker thread.
// One long-lived events socket; reconnects with backoff-free 3s spacing —
// the server being down is the common case and the poll covers the gap.
void MainWindow::connect_events() {
    if (events_.state() != QAbstractSocket::UnconnectedState) {
        return;
    }
    const int port = server_.port(server_.scheme() == "https" ? 443 : 80);
    const QString url =
        (server_.scheme() == "https" ? QStringLiteral("wss://") : QStringLiteral("ws://")) +
        server_.host() + ':' + QString::number(port) +
        "/api/v1/events?token=" + QUrl::toPercentEncoding(token_);
    events_.open(url);
}

void MainWindow::open_chat_dialog() {
    if (chat_dialog_ == nullptr) {
        const int port = server_.port(server_.scheme() == "https" ? 443 : 80);
        chat_api_ = std::make_unique<ether::client::api_client>(server_.host().toStdString(),
                                                                QString::number(port).toStdString(),
                                                                server_.scheme() == "https", false);
        chat_api_->set_token(token_.toStdString());
        const QSettings settings;
        const QString pin =
            settings.value(QStringLiteral("pin.") + server_.host() + ":" + QString::number(port))
                .toString();
        if (!pin.isEmpty()) {
            chat_api_->set_pinned_cert(pin.toStdString());
        }
        chat_bg_api_ = std::make_unique<ether::client::api_client>(
            server_.host().toStdString(), QString::number(port).toStdString(),
            server_.scheme() == "https", false);
        chat_bg_api_->set_token(token_.toStdString());
        if (!pin.isEmpty()) {
            chat_bg_api_->set_pinned_cert(pin.toStdString());
        }
        chat_dialog_ =
            new ChatDialog{std::move(chat_api_), std::move(chat_bg_api_), username_, this};
        chat_dialog_->set_push_live(events_.state() == QAbstractSocket::ConnectedState);
    }
    chat_dialog_->show();
    chat_dialog_->raise();
    chat_dialog_->activateWindow();
}

void MainWindow::navigate_to(const QString& hash) {
    show();
    raise();
    activateWindow();
    // Always load the full route URL: a hash-only hop onto a page that is
    // still booting would silently land on the app home instead.
    view_->load(QUrl{server_.toString() + hash});
}

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    emit visibility_changed(true);
}

void MainWindow::hideEvent(QHideEvent* event) {
    QMainWindow::hideEvent(event);
    emit visibility_changed(false);
}
