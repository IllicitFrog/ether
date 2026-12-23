#include "worker.hpp"

#include <QDateTime>
#include <QJsonArray>
#include <optional>

#include <filesystem>
#include <vector>

namespace {

constexpr auto kNamesRefresh = std::chrono::seconds{10};

// Semver-ish dotted compare: true when the server's version is NEWER than the
// tray's. Components compare numerically with missing ones counting as 0
// (1.2 == 1.2.0); a version that does not parse at all counts as different —
// an odd build should not silence the warning.
bool server_is_newer(const QString& server, const QString& self) {
    const auto parse = [](const QString& v) -> std::optional<std::vector<int>> {
        std::vector<int> out;
        for (const auto& part : v.split('.')) {
            bool ok = false;
            out.push_back(part.trimmed().toInt(&ok));
            if (!ok) {
                return std::nullopt;
            }
        }
        return out;
    };
    const auto server_parsed = parse(server);
    const auto self_parsed = parse(self);
    if (!server_parsed.has_value() || !self_parsed.has_value()) {
        return server != self;
    }
    for (std::size_t i = 0; i < std::max(server_parsed->size(), self_parsed->size()); ++i) {
        const int a = i < server_parsed->size() ? (*server_parsed)[i] : 0;
        const int b = i < self_parsed->size() ? (*self_parsed)[i] : 0;
        if (a != b) {
            return a > b;
        }
    }
    return false;
}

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
    // Version drift is checked shortly after start and then on a slow
    // cadence: a stale tray warns without waiting for the first interval.
    connect(&version_timer_, &QTimer::timeout, this, &SyncWorker::check_version);
    version_timer_.setInterval(std::chrono::minutes{30});
    QTimer::singleShot(std::chrono::seconds{3}, this, &SyncWorker::check_version);
    version_timer_.start();
}

void SyncWorker::set_paused(bool paused) {
    paused_ = paused;
}

void SyncWorker::bind_folder(const QString& space_id, const QString& space_name,
                             const QString& folder, const QString& direction) {
    FolderBinding binding;
    binding.space_id = space_id;
    binding.space_name = space_name;
    binding.folder = folder;
    // Bindings saved before the direction existed read back empty: they are
    // plain both-ways pairs, which is what they always were.
    binding.direction = direction.isEmpty() ? QStringLiteral("both") : direction;
    bindings_[space_id] = binding;
    // Narrow UTF-8 paths everywhere but Windows, where native wide is the
    // only lossless spelling (std::filesystem reads narrow as the ANSI codepage).
#if defined(_WIN32)
    const std::filesystem::path root{folder.toStdWString()};
#else
    const std::filesystem::path root{folder.toStdString()};
#endif
    try {
        const auto engine_direction = direction == "push"   ? ether::client::sync_direction::push
                                      : direction == "pull" ? ether::client::sync_direction::pull
                                                            : ether::client::sync_direction::both;
        engines_[space_id] = std::make_unique<ether::client::sync_engine>(
            // state_dir = {} keeps the engine-derived user state root.
            *api_, ether::client::sync_engine::options{.root = root,
                                                       .space_id = space_id.toStdString(),
                                                       .direction = engine_direction,
                                                       .state_dir = {}});
    } catch (const std::exception& err) {
        // A failed ctor leaves no engine: forget the half-made binding and
        // say why — the throw must not reach the worker thread.
        bindings_.erase(space_id);
        emit status(tr("Cannot bind %1: %2").arg(folder, QString::fromStdString(err.what())));
        return;
    }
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
                        {"direction", binding.direction},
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

void SyncWorker::check_version() {
    QString server;
    try {
        server = QString::fromStdString(api_->server_version());
    } catch (const ether::client::client_error&) {
        return; // server too old to answer, or unreachable: retry next tick
    } catch (const std::exception&) {
        return;
    }
    // Only a tray OLDER than its server is out of date: a newer tray against
    // a lagging server is the operator's problem, not a user-facing nag.
    if (!server_is_newer(server, QLatin1String(ETHER_VERSION))) {
        return;
    }
    // One toast per distinct server version per run: a nag every 30 minutes
    // trains people to dismiss it, and a restart re-warns (cheap to see).
    if (!warned_versions_.insert(server).second) {
        return;
    }
    emit update_available(server);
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
    // Per-binding back-off: skip until this binding's next attempt is due.
    if (std::chrono::steady_clock::now() < binding.next_attempt) {
        return;
    }
    binding.busy = true;
    emit state_changed(bindings_description());
    emit status(tr("Syncing %1…").arg(binding.space_name));
    try {
        binding.last_stats = it->second->sync_once();
        binding.last_error.clear();
        binding.consecutive_errors = 0;
        binding.next_attempt = {};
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
        ++binding.consecutive_errors;
    } catch (const std::exception& err) {
        binding.last_error = QString::fromLocal8Bit(err.what());
        emit status(tr("%1 error: %2").arg(binding.space_name, binding.last_error));
        ++binding.consecutive_errors;
    }
    binding.busy = false;
    if (binding.consecutive_errors > 0) {
        // Exponential back-off (5s base, x2, capped at 60s); other bindings
        // keep their own cadence.
        binding.next_attempt = std::chrono::steady_clock::now() +
                               std::chrono::seconds{std::min(
                                   60, 5 * (1 << std::min(4, binding.consecutive_errors - 1)))};
    }
    emit state_changed(bindings_description());
}
