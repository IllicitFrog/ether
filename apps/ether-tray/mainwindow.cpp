#include "mainwindow.hpp"

#include "worker.hpp"

#include <QInputDialog>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace {

// Ether palette in QSS: coral primary, peach accents, warm dark sidebar.
constexpr const char* kPalette =
    "QMainWindow { background: #FAF5F0; }"
    "#sidebar { background: #2A1611; border: none; }"
    "#wordmark { color: #F3E4DA; font-size: 24px; font-weight: 800; }"
    "#account { color: #B99A8A; font-size: 12px; }"
    "#side-label { color: #B99A8A; font-size: 11px; font-weight: 700; }"
    "QListWidget#spaces { background: transparent; border: none; color: #F3E4DA;"
    "  font-size: 14px; outline: none; }"
    "QListWidget#spaces::item { padding: 8px 10px; border-radius: 8px; }"
    "QListWidget#spaces::item:hover { background: rgba(255,131,64,0.15); }"
    "QListWidget#spaces::item:selected { background: #E35336; color: white; }"
    "#page-title { color: #2D1C15; font-size: 20px; font-weight: 700; }"
    "#hint { color: #8A7365; }"
    "QTreeWidget, QListWidget { background: #FFFFFF; border: 1px solid #F0E2D6;"
    "  border-radius: 10px; outline: none; }"
    "QTreeWidget::item, QListWidget::item { padding: 5px; }"
    "QTreeWidget::item:selected, QListWidget::item:selected { background: #F5B673;"
    "  color: #2D1C15; }"
    "QHeaderView::section { background: #FDFAF6; border: none; padding: 6px;"
    "  color: #8A7365; font-weight: 600; }"
    "QPushButton { background: #E35336; color: white; border: none; border-radius: 8px;"
    "  padding: 8px 14px; font-weight: 600; }"
    "QPushButton:hover { background: #C74126; }"
    "QPushButton#ghost, QListWidget#nav { background: #FFFFFF; color: #2D1C15;"
    "  border: 1px solid #F0E2D6; }"
    "QPushButton#ghost:hover { border-color: #FF8340; color: #C74126; }"
    "QListWidget#nav { border: none; background: transparent; color: #F3E4DA;"
    "  font-size: 13px; }"
    "QListWidget#nav::item { padding: 7px 10px; border-radius: 8px; }"
    "QListWidget#nav::item:hover { background: rgba(255,131,64,0.15); }"
    "QListWidget#nav::item:selected { background: rgba(255,131,64,0.28); color: #FF8340;"
    "  font-weight: 600; }"
    "QPushButton:disabled { background: #D8CCC2; }";

} // namespace

MainWindow::MainWindow(QString host, QString port, QString token, QString email, SyncWorker* worker,
                       bool tls, QWidget* parent)
    : QMainWindow{parent}, host_{std::move(host)}, port_{std::move(port)}, token_{std::move(token)},
      email_{std::move(email)}, tls_{tls}, worker_{worker} {
    setWindowTitle(tr("Ether — %1").arg(email_));
    resize(1020, 640);
    setStyleSheet(kPalette);

    auto* sidebar = new QWidget{this};
    sidebar->setObjectName("sidebar");
    const int side_width = 230;

    auto* wordmark = new QLabel(tr("eth<span style=\"color:#FF8340\">er</span>"), sidebar);
    wordmark->setObjectName("wordmark");
    auto* account = new QLabel(email_, sidebar);
    account->setObjectName("account");
    account->setWordWrap(true);

    auto* spaces_label = new QLabel{tr("SPACES"), sidebar};
    spaces_label->setObjectName("side-label");
    spaces_ = new QListWidget{sidebar};
    spaces_->setObjectName("spaces");

    auto* new_space = new QPushButton{tr("+ New space"), sidebar};
    new_space->setObjectName("ghost");

    auto* nav = new QListWidget{sidebar};
    nav->setObjectName("nav");
    auto* groups_nav = new QListWidgetItem{tr("Groups"), nav};
    groups_nav->setData(Qt::UserRole, "groups");
    auto* sync_nav = new QListWidgetItem{tr("Folder sync"), nav};
    sync_nav->setData(Qt::UserRole, "sync");
    auto* admin_nav = new QListWidgetItem{tr("Admin"), nav};
    admin_nav->setData(Qt::UserRole, "admin");
    auto* settings_nav = new QListWidgetItem{tr("Settings"), nav};
    settings_nav->setData(Qt::UserRole, "settings");

    auto* side_layout = new QVBoxLayout{sidebar};
    side_layout->setContentsMargins(14, 18, 14, 14);
    side_layout->addWidget(wordmark);
    side_layout->addWidget(account);
    side_layout->addSpacing(14);
    side_layout->addWidget(spaces_label);
    side_layout->addWidget(spaces_, 1);
    side_layout->addWidget(new_space);
    side_layout->addSpacing(10);
    side_layout->addWidget(nav);

    browser_ = new BrowserPage{worker_, this};
    plugin_page_ = new PluginPage{worker_, this};
    admin_page_ = new AdminPage{worker_, this};
    settings_page_ = new SettingsPage{worker_, this};
    groups_page_ = new GroupsPage{worker_, this};
    sync_page_ = new SyncPage{host_, port_, token_, tls, this};
    stack_ = new QStackedWidget{this};
    stack_->addWidget(browser_);
    stack_->addWidget(plugin_page_);
    stack_->addWidget(admin_page_);
    stack_->addWidget(settings_page_);
    stack_->addWidget(groups_page_);
    stack_->addWidget(sync_page_);

    auto* body = new QWidget{this};
    auto* body_layout = new QHBoxLayout{body};
    body_layout->setContentsMargins(0, 0, 0, 0);
    body_layout->setSpacing(0);
    sidebar->setFixedWidth(side_width);
    body_layout->addWidget(sidebar);
    body_layout->addWidget(stack_, 1);
    setCentralWidget(body);

    connect(spaces_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        const QString id = item->data(Qt::UserRole).toString();
        const QString kind = spaces_kinds_.value(id, "files");
        if (kind != "files") {
            stack_->setCurrentWidget(plugin_page_);
            plugin_page_->open_space(id, item->text());
        } else {
            open_space(id, item->text());
        }
    });
    connect(new_space, &QPushButton::clicked, this, &MainWindow::create_space);
    connect(nav, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        const QString target = item->data(Qt::UserRole).toString();
        if (target == "groups") {
            stack_->setCurrentWidget(groups_page_);
            groups_page_->reload();
        } else if (target == "admin") {
            stack_->setCurrentWidget(admin_page_);
            admin_page_->reload();
        } else if (target == "settings") {
            stack_->setCurrentWidget(settings_page_);
            settings_page_->reload();
        } else {
            stack_->setCurrentWidget(sync_page_);
        }
    });

    // worker -> page state
    connect(worker_, &SyncWorker::bindings_changed, sync_page_, &SyncPage::refresh_bindings);
    connect(this, &MainWindow::spaces_changed, this, &MainWindow::refresh_spaces);
    refresh_spaces();
}

void MainWindow::open_space(const QString& space_id, const QString& space_name) {
    stack_->setCurrentWidget(browser_);
    browser_->open_space(space_id, space_name);
}

void MainWindow::refresh_spaces() {
    QMetaObject::invokeMethod(worker_, [this]() {
        QString error;
        QJsonArray payload;
        try {
            for (const auto& space : worker_->api().list_spaces()) {
                payload.append(QJsonObject{{"id", QString::fromStdString(space.id)},
                                           {"name", QString::fromStdString(space.name)},
                                           {"kind", QString::fromStdString(space.kind)}});
            }
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error, payload]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }
            spaces_->clear();
            spaces_kinds_.clear();
            for (const auto& value : payload) {
                const QJsonObject space = value.toObject();
                auto* item = new QListWidgetItem{space["name"].toString(), spaces_};
                item->setData(Qt::UserRole, space["id"].toString());
                spaces_kinds_[space["id"].toString()] = space["kind"].toString();
            }
        });
    });
}

void MainWindow::create_space() {
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("New space"), tr("Space name"),
                                               QLineEdit::Normal, QString{}, &ok);
    if (!ok || name.trimmed().isEmpty()) {
        return;
    }
    QMetaObject::invokeMethod(worker_, [this, name]() {
        QStringList kinds;
        try {
            for (const auto& p : worker_->api().list_plugins()) {
                kinds.append(QString::fromStdString(p.kind));
            }
        } catch (const std::exception&) {
            kinds = QStringList{"files"};
        }
        if (kinds.isEmpty()) {
            kinds.append("files");
        }
        QMetaObject::invokeMethod(this, [this, name, kinds]() {
            bool kind_ok = false;
            const QString kind = QInputDialog::getItem(
                this, tr("Space kind"), tr("Choose space type"), kinds, 0, false, &kind_ok);
            if (!kind_ok || kind.isEmpty()) {
                return;
            }
            QMetaObject::invokeMethod(worker_, [this, name, kind]() {
                QString error;
                QString space_id;
                try {
                    space_id = QString::fromStdString(
                        worker_->api().create_space(name.toStdString(), kind.toStdString()).id);
                } catch (const std::exception& err) {
                    error = QString::fromLocal8Bit(err.what());
                }
                QMetaObject::invokeMethod(this, [this, error, name, kind, space_id]() {
                    if (!error.isEmpty()) {
                        QMessageBox::warning(this, tr("Ether"), error);
                        return;
                    }
                    emit spaces_changed();
                    if (kind != "files") {
                        stack_->setCurrentWidget(plugin_page_);
                        plugin_page_->open_space(space_id, name);
                    } else {
                        open_space(space_id, name);
                    }
                });
            });
        });
    });
}
