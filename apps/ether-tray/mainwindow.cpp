#include "mainwindow.hpp"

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
void accept_self_signed(const QWebEngineCertificateError& error) {
    if (error.isOverridable()) {
        const_cast<QWebEngineCertificateError&>(error).acceptCertificate();
    }
}

} // namespace

MainWindow::MainWindow(const QUrl& server, const QString& username, const QString& token,
                       SyncWorker* worker, QWidget* parent)
    : QMainWindow{parent}, server_{server}, username_{username}, token_{token}, worker_{worker} {
    setWindowTitle(tr("Ether — %1").arg(username_));
    resize(1180, 760);

    view_ = new QWebEngineView{this};
    connect(view_->page(), &QWebEnginePage::certificateError, this,
            [](const QWebEngineCertificateError& error) { accept_self_signed(error); });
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
