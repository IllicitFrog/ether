#include "mainwindow.hpp"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSettings>
#include <QSslCertificate>
#include <QSslError>

#include "call_manager.hpp"
#include "chat_dialog.hpp"
#include "contacts_dialog.hpp"
#include "notes_dialog.hpp"
#include "sync_dialog.hpp"
#include "vault_dialog.hpp"
#include "worker.hpp"

#include <QWebEngineCertificateError>
#include <QWebEnginePage>
#include <QWebEnginePermission>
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

// Same pin rule for raw sockets (events websocket, ticket request): accept
// only the stored leaf; with no pin nothing is accepted — fail closed.
QList<QSslError> pinned_errors(const QList<QSslError>& errors, const QString& pin) {
    QList<QSslError> accept;
    if (pin.isEmpty()) {
        return accept;
    }
    for (const auto& error : errors) {
        const QString digest =
            QString::fromLatin1(error.certificate().digest(QCryptographicHash::Sha256).toHex());
        if (digest == pin) {
            accept.append(error);
        }
    }
    return accept;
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
    cert_pin_ = pin;
    view_ = new QWebEngineView{this};
    connect(view_->page(), &QWebEnginePage::certificateError, this,
            [pin](const QWebEngineCertificateError& error) { accept_self_signed(error, pin); });
    // Events socket: accept only the pinned leaf; handshake failures fire
    // no `disconnected`, so errors restart the reconnect timer.
    connect(&events_, &QWebSocket::sslErrors, this, [this](const QList<QSslError>& errors) {
        const auto accept = pinned_errors(errors, cert_pin_);
        if (!accept.isEmpty()) {
            events_.ignoreSslErrors(accept);
        }
    });
    connect(&events_, &QWebSocket::connected, this, [this] {
        qWarning() << "events: socket connected";
        // Push refresh only works while the socket does; the dialog may not
        // exist yet (this fires during construction).
        if (chat_dialog_ != nullptr) {
            chat_dialog_->set_push_live(true);
        }
    });
    connect(&events_, &QWebSocket::errorOccurred, this, [this](QAbstractSocket::SocketError error) {
        qWarning() << "events: socket error" << error;
        events_retry_.start(3000);
    });
    // QtWebEngine denies capture silently without this; only the hosted
    // server origin gets it.
    connect(view_->page(), &QWebEnginePage::permissionRequested, this,
            [this](QWebEnginePermission request) {
                const int fallback = server_.scheme() == "https" ? 443 : 80;
                const QUrl origin = request.origin();
                const bool ours = origin.scheme() == server_.scheme() &&
                                  origin.host() == server_.host() &&
                                  origin.port(fallback) == server_.port(fallback);
                using Type = QWebEnginePermission::PermissionType;
                const bool capture = request.permissionType() == Type::MediaAudioCapture ||
                                     request.permissionType() == Type::MediaVideoCapture ||
                                     request.permissionType() == Type::MediaAudioVideoCapture ||
                                     request.permissionType() == Type::DesktopVideoCapture ||
                                     request.permissionType() == Type::DesktopAudioVideoCapture;
                if (ours && capture) {
                    request.grant();
                } else {
                    request.deny();
                }
            });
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
        const auto call = doc.value(QStringLiteral("call")).toObject();
        if (!call.isEmpty() && call_manager_ != nullptr) {
            call_manager_->on_frame(call);
        }
    });
    connect(&events_, &QWebSocket::disconnected, this, [this]() {
        if (chat_dialog_ != nullptr) {
            chat_dialog_->set_push_live(false);
        }
        events_retry_.start(3000);
    });
    connect_events();
    connect(view_, &QWebEngineView::loadStarted, this, [this]() { page_loaded_ = false; });
    connect(view_, &QWebEngineView::loadFinished, this, [this](bool ok) {
        page_loaded_ = ok && !page_loaded_; // loadStarted already cleared it
    });
    // Seeds the web app's token; profile-wide, so it origin-gates itself —
    // the token must never land in another origin's localStorage. Browsers
    // omit the default port from location.origin, so the comparison origin
    // must too: "https://host" would otherwise never equal "https://host:443"
    // and the webview would show its login on every launch.
    QWebEngineScript sso;
    sso.setName(QStringLiteral("ether-tray-sso"));
    sso.setInjectionPoint(QWebEngineScript::InjectionPoint::DocumentCreation);
    sso.setWorldId(QWebEngineScript::MainWorld);
    sso.setRunsOnSubFrames(false);
    const int sso_port = server_.port(server_.scheme() == "https" ? 443 : 80);
    const bool sso_default_port =
        server_.scheme() == QStringLiteral("https") ? sso_port == 443 : sso_port == 80;
    const QString origin =
        sso_default_port
            ? QStringLiteral("%1://%2").arg(server_.scheme(), server_.host())
            : QStringLiteral("%1://%2:%3").arg(server_.scheme(), server_.host()).arg(sso_port);
    QString escaped = token_;
    escaped.replace('\\', "\\\\").replace('\'', "\\'");
    QString origin_escaped = origin;
    origin_escaped.replace('\\', "\\\\").replace('\'', "\\'");
    sso.setSourceCode(QStringLiteral("try { if (location.origin === '%2') { "
                                     "localStorage.setItem('ether.token', '%1'); "
                                     "localStorage.removeItem('ether.user'); } } catch (e) {}")
                          .arg(escaped, origin_escaped));
    view_->page()->profile()->scripts()->insert(sso);
    setCentralWidget(view_);
    view_->load(server_);

    // The call manager exists for the whole session: an incoming call must
    // ring before any dialog is opened, so it gets its own client now.
    const int port = server_.port(server_.scheme() == "https" ? 443 : 80);
    auto call_api = std::make_unique<ether::client::api_client>(server_.host().toStdString(),
                                                                QString::number(port).toStdString(),
                                                                server_.scheme() == "https", true);
    call_api->set_token(token_.toStdString());
    const QSettings call_settings;
    const QString call_pin =
        call_settings.value(QStringLiteral("pin.") + server_.host() + ":" + QString::number(port))
            .toString();
    if (!call_pin.isEmpty()) {
        call_api->set_pinned_cert(call_pin.toStdString());
    }
    call_manager_ = new CallManager{std::move(call_api), this};
    // The chat dialog comes up hidden: calls lean on its era keys and rosters
    // even before the user opens it once.
    ensure_chat_dialog();

    // Created once so live binding state persists between opens.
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

// A GUI-thread client for a native dialog: the worker's client lives on the
// worker thread, and dialogs run on the GUI thread.
ether::client::api_client* MainWindow::make_dialog_client() {
    const int port = server_.port(server_.scheme() == "https" ? 443 : 80);
    auto client = std::make_unique<ether::client::api_client>(server_.host().toStdString(),
                                                              QString::number(port).toStdString(),
                                                              server_.scheme() == "https", true);
    client->set_token(token_.toStdString());
    const QSettings settings;
    const QString pin =
        settings.value(QStringLiteral("pin.") + server_.host() + ":" + QString::number(port))
            .toString();
    if (!pin.isEmpty()) {
        client->set_pinned_cert(pin.toStdString());
    }
    return client.release();
}

// The vault dialog talks to the server on its own client: the worker's client
// lives on the worker thread, and this dialog runs on the GUI thread.
void MainWindow::open_vault_dialog() {
    if (vault_dialog_ == nullptr) {
        vault_api_.reset(make_dialog_client());
        vault_dialog_ = new VaultDialog{*vault_api_, username_, this};
    }
    vault_dialog_->show();
    vault_dialog_->raise();
    vault_dialog_->activateWindow();
}

// One events socket, 3s reconnects. The token never rides in the URL:
// async one-time ticket, token fallback for older servers (web parity).
void MainWindow::connect_events() {
    if (events_.state() != QAbstractSocket::UnconnectedState) {
        return;
    }
    if (events_nam_ == nullptr) {
        events_nam_ = new QNetworkAccessManager(this);
    }
    const int port = server_.port(server_.scheme() == "https" ? 443 : 80);
    const QString base =
        QStringLiteral("%1://%2:%3").arg(server_.scheme(), server_.host()).arg(port);
    QNetworkRequest ticket_request{QUrl(base + "/api/v1/ws-ticket")};
    ticket_request.setRawHeader("Authorization", "Bearer " + token_.toUtf8());
    ticket_request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    qWarning() << "events: requesting ticket from" << base
               << "app-proxy:" << QNetworkProxy::applicationProxy().type();
    // calls=true: this socket is call-capable — rings target it, and its
    // lifetime is the user's call availability.
    auto* reply = events_nam_->post(ticket_request, QByteArrayLiteral(R"({"calls": true})"));
    connect(reply, &QNetworkReply::sslErrors, this, [this, reply](const QList<QSslError>& errors) {
        const auto accept = pinned_errors(errors, cert_pin_);
        qWarning() << "events: ticket ssl errors" << errors.size() << "accepting" << accept.size();
        if (!accept.isEmpty()) {
            reply->ignoreSslErrors(accept);
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, base, port] {
        qWarning() << "events: ticket reply:" << reply->error() << reply->errorString();
        reply->deleteLater();
        QString query;
        if (reply->error() == QNetworkReply::NoError) {
            const auto ticket =
                QJsonDocument::fromJson(reply->readAll()).object().value("ticket").toString();
            if (!ticket.isEmpty()) {
                query =
                    QStringLiteral("ticket=") + QString::fromUtf8(QUrl::toPercentEncoding(ticket));
            }
        } else if (reply->error() == QNetworkReply::ContentNotFoundError) {
            // 404: the ticket endpoint is absent (older server) — the token
            // fallback is the only way in.
            query = QStringLiteral("token=") + QString::fromUtf8(QUrl::toPercentEncoding(token_));
        }
        if (query.isEmpty()) {
            // Fail closed: never put the token in the URL on a broken ticket
            // endpoint; retry on the usual cadence instead.
            qWarning() << "events: ticket unavailable, retrying";
            events_retry_.start(3000);
            return;
        }
        qWarning() << "events: opening socket with"
                   << (query.startsWith("ticket=") ? "ticket" : "token-fallback");
        // QWebSocket only accepts ws/wss schemes — the https base must be
        // translated, not reused.
        QUrl url;
        url.setScheme(server_.scheme() == "https" ? QStringLiteral("wss") : QStringLiteral("ws"));
        url.setHost(server_.host());
        url.setPort(port);
        url.setPath(QStringLiteral("/api/v1/events"));
        url.setQuery(query);
        events_.open(url);
    });
}

// Built hidden at startup: calls need era keys before any chat open.
void MainWindow::ensure_chat_dialog() {
    if (chat_dialog_ != nullptr) {
        return;
    }
    const int port = server_.port(server_.scheme() == "https" ? 443 : 80);
    chat_api_ = std::make_unique<ether::client::api_client>(server_.host().toStdString(),
                                                            QString::number(port).toStdString(),
                                                            server_.scheme() == "https", true);
    chat_api_->set_token(token_.toStdString());
    const QSettings settings;
    const QString pin =
        settings.value(QStringLiteral("pin.") + server_.host() + ":" + QString::number(port))
            .toString();
    if (!pin.isEmpty()) {
        chat_api_->set_pinned_cert(pin.toStdString());
    }
    chat_bg_api_ = std::make_unique<ether::client::api_client>(server_.host().toStdString(),
                                                               QString::number(port).toStdString(),
                                                               server_.scheme() == "https", true);
    chat_bg_api_->set_token(token_.toStdString());
    if (!pin.isEmpty()) {
        chat_bg_api_->set_pinned_cert(pin.toStdString());
    }
    chat_dialog_ = new ChatDialog{std::move(chat_api_), std::move(chat_bg_api_), username_, this};
    chat_dialog_->set_push_live(events_.state() == QAbstractSocket::ConnectedState);
    chat_dialog_->set_call_manager(call_manager_);
    call_manager_->set_dialog(chat_dialog_);
}

void MainWindow::open_chat_dialog() {
    ensure_chat_dialog();
    chat_dialog_->show();
    chat_dialog_->raise();
    chat_dialog_->activateWindow();
}

// Chat and calls stay deaf until the vault key unseals the chat identity:
// ask for it at startup with the small unlock prompt instead of silently
// missing rings — and without opening the whole chat window. Accounts
// without a chat key never see it.
void MainWindow::maybe_prompt_chat_unlock() {
    ensure_chat_dialog();
    if (chat_dialog_ != nullptr && chat_dialog_->needs_unlock()) {
        chat_dialog_->prompt_unlock();
    }
}

// Notes and contacts are plain REST (no E2EE), so they share one dialog
// client each and talk to the server synchronously, like the vault.
void MainWindow::open_notes_dialog() {
    if (notes_dialog_ == nullptr) {
        notes_api_.reset(make_dialog_client());
        notes_dialog_ = new NotesDialog{*notes_api_, this};
    }
    notes_dialog_->show();
    notes_dialog_->raise();
    notes_dialog_->activateWindow();
}

void MainWindow::open_contacts_dialog() {
    if (contacts_dialog_ == nullptr) {
        contacts_api_.reset(make_dialog_client());
        contacts_dialog_ = new ContactsDialog{*contacts_api_, this};
        // "Open chat" hands the linked account to the chat dialog, which
        // creates (or dedupes to) the DM and lands inside it.
        contacts_dialog_->set_open_chat([this](const QString& user_id) {
            open_chat_dialog();
            if (chat_dialog_ != nullptr) {
                chat_dialog_->open_dm_with(user_id.toStdString());
            }
        });
    }
    contacts_dialog_->show();
    contacts_dialog_->raise();
    contacts_dialog_->activateWindow();
}

void MainWindow::navigate_to(const QString& hash) {
    show();
    raise();
    activateWindow();
    // Appended after '#', the link cannot leave the server's origin.
    QString fragment = hash;
    if (fragment.startsWith(QLatin1Char('#'))) {
        fragment.remove(0, 1);
    }
    for (const QChar& c : fragment) {
        if (c.category() == QChar::Other_Control) {
            view_->load(server_);
            return;
        }
    }
    // Always load the full route URL: a hash-only hop onto a page that is
    // still booting would silently land on the app home instead.
    view_->load(QUrl{server_.toString() + QLatin1Char('#') + fragment});
}

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    emit visibility_changed(true);
}

void MainWindow::hideEvent(QHideEvent* event) {
    QMainWindow::hideEvent(event);
    emit visibility_changed(false);
}
