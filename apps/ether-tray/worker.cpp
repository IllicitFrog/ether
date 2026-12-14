#include "worker.hpp"

#include <QDateTime>
#include <QJsonArray>

#include <filesystem>
#include <vector>

namespace {

constexpr auto kNamesRefresh = std::chrono::seconds{10};

} // namespace

SyncWorker::SyncWorker(QString host, QString port, QString token, bool tls, QString pin,
                       QObject* parent)
    : QObject{parent}, host_{std::move(host)}, port_{std::move(port)}, token_{std::move(token)},
      ticker_{this}, debounce_{this}, notify_timer_{this} {
    api_ = std::make_unique<ether::client::api_client>(host_.toStdString(), port_.toStdString(),
                                                       tls, false);
    api_->set_token(token_.toStdString());
    if (!pin.isEmpty()) {
        // Trust-on-first-use: only the certificate captured at sign-in is
        // accepted, verified against its SHA-256 pin.
        api_->set_pinned_cert(pin.toStdString());
    }
}

// Runs on the WORKER thread (invoked from QThread::started). The timers are its
// children, so moveToThread brought them along; Qt refuses to start one from elsewhere.
void SyncWorker::init() {
    connect(&ticker_, &QTimer::timeout, this, &SyncWorker::sync_all);
    ticker_.setInterval(std::chrono::seconds{5});
    ticker_.start();
    // Filesystem events funnel into one debounced pass.
    debounce_.setSingleShot(true);
    debounce_.setInterval(std::chrono::milliseconds{800});
    connect(&debounce_, &QTimer::timeout, this, &SyncWorker::sync_all);
    // Tray toasts ride their own slower cadence, independent of sync pause.
    connect(&notify_timer_, &QTimer::timeout, this, &SyncWorker::poll_notifications);
    notify_timer_.setInterval(std::chrono::seconds{15});
    notify_timer_.start();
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

// Space names follow the server, so a rename in the web UI reaches the tray on
// the next check. Throttled: passes also run on debounced file events.
void SyncWorker::refresh_names() {
    // Keep a tray with nothing bound off the network.
    if (bindings_.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - names_checked_ < kNamesRefresh) {
        return;
    }
    names_checked_ = now;
    std::map<QString, QString> names;
    try {
        for (const auto& space : api_->list_spaces()) {
            names.emplace(QString::fromStdString(space.id), QString::fromStdString(space.name));
        }
    } catch (const std::exception&) {
        // Keep the previous names; the next check retries.
        return;
    }
    bool renamed = false;
    for (auto& [id, binding] : bindings_) {
        const auto it = names.find(id);
        if (it != names.end() && it->second != binding.space_name) {
            binding.space_name = it->second;
            renamed = true;
        }
    }
    if (renamed) {
        emit bindings_changed(bindings_description());
    }
}

void SyncWorker::watch_event() {
    if (!paused_) {
        debounce_.start();
    }
}

// New notifications become desktop toasts. The first poll seeds the seen set
// (a tray start must not toast the account's whole history); 401 rides the
// existing auth_failed handling.
void SyncWorker::poll_notifications() {
    std::vector<ether::client::notification> notes;
    try {
        notes = api_->notifications();
    } catch (const ether::client::client_error& err) {
        if (err.status() == 401) {
            emit auth_failed();
        }
        return;
    } catch (const std::exception&) {
        return; // server unreachable: the next poll retries
    }
    const bool first = seen_notes_.empty();
    std::map<QString, bool> fresh;
    int unread_chats_count = 0;
    for (const auto& note : notes) {
        const QString id = QString::fromStdString(note.id);
        const bool is_new = !seen_notes_.contains(id);
        if (is_new && !first && note.unread) {
            emit notify_arrived(QString::fromStdString(note.title),
                                QString::fromStdString(note.body),
                                QString::fromStdString(note.link));
        }
        if (note.kind == "message" && note.unread) {
            unread_chats_count += 1;
        }
        fresh[id] = true;
    }
    seen_notes_ = std::move(fresh);
    emit unread_chats(unread_chats_count);
}

void SyncWorker::sync_all() {
    if (paused_) {
        return;
    }
    refresh_names();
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
