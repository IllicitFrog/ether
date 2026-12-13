#include "worker.hpp"

#include <QDateTime>
#include <QJsonArray>

#include <filesystem>

SyncWorker::SyncWorker(QString host, QString port, QString token, bool tls, QString pin,
                       QObject* parent)
    : QObject{parent}, host_{std::move(host)}, port_{std::move(port)}, token_{std::move(token)} {
    api_ = std::make_unique<ether::client::api_client>(host_.toStdString(), port_.toStdString(),
                                                       tls, false);
    api_->set_token(token_.toStdString());
    if (!pin.isEmpty()) {
        // Trust-on-first-use: only the certificate captured at sign-in is
        // accepted, verified against its SHA-256 pin.
        api_->set_pinned_cert(pin.toStdString());
    }
}

// Runs on the WORKER thread (invoked from QThread::started): timers must be
// created and started in their owner's thread, and the ctor runs on the GUI
// thread before moveToThread.
void SyncWorker::init() {
    connect(&ticker_, &QTimer::timeout, this, &SyncWorker::sync_all);
    ticker_.setInterval(std::chrono::seconds{5});
    ticker_.start();
    // Filesystem events funnel into one debounced pass.
    debounce_.setSingleShot(true);
    debounce_.setInterval(std::chrono::milliseconds{800});
    connect(&debounce_, &QTimer::timeout, this, &SyncWorker::sync_all);
}

void SyncWorker::set_paused(bool paused) {
    paused_ = paused;
}

void SyncWorker::bind_folder(const QString& space_id, const QString& space_name,
                             const QString& folder) {
    FolderBinding binding;
    binding.space_id = space_id;
    binding.space_name = space_name;
    binding.folder = folder;
    bindings_[space_id] = binding;
    engines_[space_id] = std::make_unique<ether::client::sync_engine>(
        *api_,
        ether::client::sync_engine::options{.root = std::filesystem::path{folder.toStdWString()},
                                            .space_id = space_id.toStdString()});
    emit bindings_changed(bindings_description());
    sync_all();
}

void SyncWorker::unbind_folder(const QString& space_id) {
    bindings_.erase(space_id);
    engines_.erase(space_id);
    emit bindings_changed(bindings_description());
}

QJsonObject SyncWorker::bindings_description() const {
    QJsonArray out;
    for (const auto& [id, binding] : bindings_) {
        out.append(
            QJsonObject{{"space_id", binding.space_id},
                        {"space_name", binding.space_name},
                        {"folder", binding.folder},
                        {"busy", binding.busy},
                        {"error", binding.last_error},
                        {"last_pass", binding.last_pass},
                        {"pushed", static_cast<double>(binding.last_stats.pushed_files)},
                        {"pulled", static_cast<double>(binding.last_stats.pulled_files)},
                        {"uploaded", static_cast<double>(binding.last_stats.uploaded_chunks)},
                        {"deduped", static_cast<double>(binding.last_stats.deduped_chunks)}});
    }
    return QJsonObject{{"bindings", out}, {"paused", paused_}};
}

void SyncWorker::refresh_spaces() {
    QJsonArray out;
    try {
        for (const auto& space : api_->list_spaces()) {
            out.append(QJsonObject{{"id", QString::fromStdString(space.id)},
                                   {"name", QString::fromStdString(space.name)}});
        }
        emit spaces_ready(out);
    } catch (const std::exception&) {
        // Leave the previous list in place; the menu shows its own error hint.
    }
}

void SyncWorker::watch_event() {
    if (!paused_) {
        debounce_.start();
    }
}

void SyncWorker::sync_all() {
    if (paused_) {
        return;
    }
    for (auto& [id, binding] : bindings_) {
        run_binding(binding);
    }
}

void SyncWorker::run_binding(FolderBinding& binding) {
    auto it = engines_.find(binding.space_id);
    if (it == engines_.end() || binding.busy) {
        return;
    }
    binding.busy = true;
    emit state_changed(bindings_description());
    emit status(tr("Syncing %1…").arg(binding.space_name));
    try {
        binding.last_stats = it->second->sync_once();
        binding.last_error.clear();
        consecutive_errors_ = 0;
        binding.last_pass = QLocale{}.toString(QDateTime::currentDateTime(), QLocale::ShortFormat);
        emit status(tr("%1 up to date (%2 pushed, %3 pulled)")
                        .arg(binding.space_name)
                        .arg(binding.last_stats.pushed_files)
                        .arg(binding.last_stats.pulled_files));
    } catch (const ether::client::client_error& err) {
        if (err.status() == 401) {
            binding.last_error = tr("Signed out elsewhere");
            emit auth_failed();
        } else {
            binding.last_error = QString::fromStdString(err.title());
            emit status(tr("%1 error: %2").arg(binding.space_name, binding.last_error));
        }
        ++consecutive_errors_;
    } catch (const std::exception& err) {
        binding.last_error = QString::fromLocal8Bit(err.what());
        emit status(tr("%1 error: %2").arg(binding.space_name, binding.last_error));
        ++consecutive_errors_;
    }
    binding.busy = false;
    // An unreachable server should not be retried at full cadence forever:
    // back off exponentially (5s base, x2, capped at 60s) until a pass
    // succeeds again.
    ticker_.setInterval(
        consecutive_errors_ > 0
            ? std::chrono::seconds{std::min(60, 5 * (1 << std::min(4, consecutive_errors_ - 1)))}
            : std::chrono::seconds{5});
    emit state_changed(bindings_description());
}
