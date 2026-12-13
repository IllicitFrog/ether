#include "mainwindow.hpp"

#include <QCryptographicHash>
#include <QSettings>
#include <QSslCertificate>

#include "sync_dialog.hpp"
#include "worker.hpp"

#include <QWebEngineCertificateError>
#include <QWebEnginePage>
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

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    emit visibility_changed(true);
}

void MainWindow::hideEvent(QHideEvent* event) {
    QMainWindow::hideEvent(event);
    emit visibility_changed(false);
}
