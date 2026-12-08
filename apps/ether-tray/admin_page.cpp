#include "admin_page.hpp"

#include "worker.hpp"

#include <QComboBox>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>

namespace {

// Tables want room, but full-window width makes rows unreadable.
constexpr int kContentWidth = 920;

QString human_bytes(std::int64_t n) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(n);
    int unit = 0;
    while (v >= 1024.0 && unit < 4) {
        v /= 1024.0;
        ++unit;
    }
    return QString{"%1 %2"}.arg(v, 0, 'f', 1).arg(units[unit]);
}

// Uniform card: soft surface, heading, padded body returned via body layout.
QVBoxLayout* card(const QString& title, QWidget* parent) {
    auto* frame = new QFrame{parent};
    frame->setStyleSheet(
        "QFrame { background: #FFFBF7; border: 1px solid #EADFD5; border-radius: 10px; }");
    auto* outer = new QVBoxLayout{frame};
    outer->setContentsMargins(16, 12, 16, 14);
    outer->setSpacing(10);
    auto* head = new QLabel{title, frame};
    head->setStyleSheet("font-weight: 600; font-size: 15px; border: none;");
    outer->addWidget(head);
    auto* body = new QVBoxLayout{};
    body->setSpacing(8);
    outer->addLayout(body);
    parent->layout()->addWidget(frame);
    return body;
}

void clear_layout(QVBoxLayout* lay) {
    while (QLayoutItem* item = lay->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
}

QLabel* muted(const QString& text, QWidget* parent) {
    auto* label = new QLabel{text, parent};
    label->setStyleSheet("color: #7A6B63; border: none;");
    label->setWordWrap(true);
    return label;
}

} // namespace

AdminPage::AdminPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    container_ = new QWidget{this};
    container_->setMaximumWidth(kContentWidth);
    root_layout_ = new QVBoxLayout{container_};
    root_layout_->setContentsMargins(16, 16, 16, 24);
    root_layout_->setSpacing(16);

    scroll_ = new QScrollArea{this};
    scroll_->setWidgetResizable(true);
    scroll_->setWidget(container_);
    scroll_->setStyleSheet("QScrollArea { border: none; background: transparent; }");
    scroll_->setAlignment(Qt::AlignTop | Qt::AlignHCenter);

    auto* outer = new QVBoxLayout{this};
    outer->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(scroll_);
}

void AdminPage::reload() {
    load_all();
}

void AdminPage::admin_get(const char* path, void (AdminPage::*on_success)(const QByteArray&)) {
    const std::string target = path;
    QMetaObject::invokeMethod(worker_, [this, target, on_success]() {
        QString error;
        QByteArray body;
        try {
            body = QByteArray::fromStdString(worker_->api().admin_get(target));
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error, body, on_success]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }
            (this->*on_success)(body);
        });
    });
}

void AdminPage::load_all() {
    clear_layout(root_layout_);
    auto* title = new QLabel{tr("Admin"), container_};
    title->setObjectName("page-title");
    root_layout_->addWidget(title);

    // Fixed slots: async sections land in a stable order regardless of which
    // response arrives first.
    stats_body_ = card(tr("Overview"), container_);
    settings_body_ = card(tr("Instance settings"), container_);
    users_body_ = card(tr("Users"), container_);
    plugins_body_ = card(tr("Plugins"), container_);
    audit_body_ = card(tr("Audit log"), container_);
    root_layout_->addStretch(1);

    admin_get("/api/v1/admin/stats", &AdminPage::show_stats);
    admin_get("/api/v1/admin/settings", &AdminPage::show_settings);
    admin_get("/api/v1/admin/users", &AdminPage::show_users);
    admin_get("/api/v1/admin/plugins", &AdminPage::show_plugins);
    admin_get("/api/v1/admin/audit?limit=100", &AdminPage::show_audit);
}

void AdminPage::show_stats(const QByteArray& body) {
    clear_layout(stats_body_);
    const QJsonObject stats = QJsonDocument::fromJson(body).object();
    auto* grid = new QGridLayout{};
    grid->setSpacing(10);
    const std::vector<std::pair<QString, QString>> cards = {
        {"Users", QString::number(stats["users"].toInt())},
        {"Spaces", QString::number(stats["spaces"].toInt())},
        {"Live nodes", QString::number(stats["nodes"].toInt())},
        {"Chunks", QString::number(stats["chunks"].toInt())},
        {"Storage", human_bytes(static_cast<std::int64_t>(stats["storage_bytes"].toDouble()))},
        {"Plugins", QString{"%1/%2 on"}
                        .arg(stats["plugins_enabled"].toInt())
                        .arg(stats["plugins_loaded"].toInt())},
    };
    int col = 0;
    int row = 0;
    for (const auto& [label, value] : cards) {
        auto* box = new QFrame{container_};
        box->setStyleSheet(
            "QFrame { background: #FFFFFF; border: 1px solid #F0E6DB; border-radius: 8px; }");
        auto* lay = new QVBoxLayout{box};
        lay->setContentsMargins(12, 10, 12, 10);
        lay->setSpacing(2);
        auto* v = new QLabel{value, box};
        v->setStyleSheet("font-size: 20px; font-weight: 700; border: none;");
        auto* l = new QLabel{label, box};
        l->setStyleSheet("color: #7A6B63; font-size: 12px; border: none;");
        lay->addWidget(v);
        lay->addWidget(l);
        grid->addWidget(box, row, col);
        col = (col + 1) % 3;
        if (col == 0) {
            ++row;
        }
    }
    stats_body_->addLayout(grid);
}

void AdminPage::show_settings(const QByteArray& body) {
    clear_layout(settings_body_);
    const QJsonObject settings = QJsonDocument::fromJson(body).object();

    auto* line = new QFrame{container_};
    line->setStyleSheet(
        "QFrame { background: #FFFFFF; border: 1px solid #F0E6DB; border-radius: 8px; }");
    auto* row = new QHBoxLayout{line};
    row->setContentsMargins(12, 8, 12, 8);
    row->setSpacing(12);
    auto* label = new QLabel{tr("Keep deleted spaces recoverable for"), line};
    label->setStyleSheet("border: none;");
    auto* days = new QSpinBox{line};
    days->setRange(0, 3650);
    days->setValue(settings["space_grace_days"].toInt());
    days->setSuffix(tr(" day(s)"));
    days->setMaximumWidth(150);
    auto* save = new QPushButton{tr("Save"), line};
    save->setMaximumWidth(96);
    row->addWidget(label, 1);
    row->addWidget(days);
    row->addWidget(save);
    settings_body_->addWidget(line);
    settings_body_->addWidget(
        muted(tr("0 disables recovery; expired spaces purge hourly and on GC."), container_));

    connect(save, &QPushButton::clicked, this, [this, days]() {
        const QJsonObject patch{{"space_grace_days", days->value()}};
        QMetaObject::invokeMethod(worker_, [this, patch]() {
            QString failure;
            try {
                worker_->api().admin_send(
                    "PATCH", "/api/v1/admin/settings",
                    QString::fromUtf8(QJsonDocument{patch}.toJson(QJsonDocument::Compact))
                        .toStdString());
            } catch (const std::exception& err) {
                failure = QString::fromLocal8Bit(err.what());
            }
            QMetaObject::invokeMethod(this, [this, failure]() {
                if (!failure.isEmpty()) {
                    QMessageBox::warning(this, tr("Ether"), failure);
                }
                load_all();
            });
        });
    });
}

void AdminPage::show_users(const QByteArray& body) {
    clear_layout(users_body_);
    const QJsonArray users = QJsonDocument::fromJson(body).array();
    auto* table = new QTableWidget{static_cast<int>(users.size()), 5, container_};
    table->setHorizontalHeaderLabels({tr("Email"), tr("Role"), tr("Quota (GiB)"), tr("Used"), ""});
    table->horizontalHeader()->setStretchLastSection(false);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table->verticalHeader()->setVisible(false);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setWordWrap(false);
    table->setAlternatingRowColors(true);

    for (int i = 0; i < users.size(); ++i) {
        const QJsonObject u = users[i].toObject();
        const QString uid = u["id"].toString();
        table->setItem(i, 0, new QTableWidgetItem{u["email"].toString()});

        auto* role = new QComboBox{table};
        role->addItems({"user", "admin"});
        role->setCurrentText(u["role"].toString());
        table->setCellWidget(i, 1, role);

        auto* quota = new QSpinBox{table};
        quota->setRange(0, 100000);
        quota->setValue(static_cast<int>(u["quota_bytes"].toDouble() / (1024.0 * 1024 * 1024)));
        table->setCellWidget(i, 2, quota);

        table->setItem(i, 3,
                       new QTableWidgetItem{
                           human_bytes(static_cast<std::int64_t>(u["used_bytes"].toDouble()))});

        auto* actions = new QWidget{table};
        auto* row = new QHBoxLayout{actions};
        row->setContentsMargins(4, 2, 4, 2);
        row->setSpacing(6);
        auto* save = new QPushButton{tr("Save"), actions};
        auto* toggle =
            new QPushButton{u["disabled"].toBool() ? tr("Enable") : tr("Disable"), actions};
        row->addWidget(save);
        row->addWidget(toggle);
        table->setCellWidget(i, 4, actions);

        connect(save, &QPushButton::clicked, this, [this, uid, role, quota]() {
            const QJsonObject patch{{"role", role->currentText()},
                                    {"quota_bytes", quota->value() * 1024LL * 1024 * 1024}};
            QMetaObject::invokeMethod(worker_, [this, uid, patch]() {
                QString failure;
                try {
                    worker_->api().admin_send(
                        "PATCH", "/api/v1/admin/users/" + uid.toStdString(),
                        QString::fromUtf8(QJsonDocument{patch}.toJson(QJsonDocument::Compact))
                            .toStdString());
                } catch (const std::exception& err) {
                    failure = QString::fromLocal8Bit(err.what());
                }
                QMetaObject::invokeMethod(this, [this, failure]() {
                    if (!failure.isEmpty()) {
                        QMessageBox::warning(this, tr("Ether"), failure);
                    }
                    load_all();
                });
            });
        });
        connect(
            toggle, &QPushButton::clicked, this, [this, uid, disabled = u["disabled"].toBool()]() {
                const QJsonObject patch{{"disabled", !disabled}};
                QMetaObject::invokeMethod(worker_, [this, uid, patch]() {
                    QString failure;
                    try {
                        worker_->api().admin_send(
                            "PATCH", "/api/v1/admin/users/" + uid.toStdString(),
                            QString::fromUtf8(QJsonDocument{patch}.toJson(QJsonDocument::Compact))
                                .toStdString());
                    } catch (const std::exception& err) {
                        failure = QString::fromLocal8Bit(err.what());
                    }
                    QMetaObject::invokeMethod(this, [this, failure]() {
                        if (!failure.isEmpty()) {
                            QMessageBox::warning(this, tr("Ether"), failure);
                        }
                        load_all();
                    });
                });
            });
    }
    users_body_->addWidget(table);
}

void AdminPage::show_plugins(const QByteArray& body) {
    clear_layout(plugins_body_);
    const QJsonArray plugins = QJsonDocument::fromJson(body).array();

    auto* head = new QWidget{container_};
    auto* head_lay = new QHBoxLayout{head};
    head_lay->setContentsMargins(0, 0, 0, 0);
    head_lay->setSpacing(8);
    head_lay->addStretch(1);
    auto* reload_btn = new QPushButton{tr("Reload all"), head};
    head_lay->addWidget(reload_btn);
    plugins_body_->addWidget(head);

    connect(reload_btn, &QPushButton::clicked, this, [this]() {
        QMetaObject::invokeMethod(worker_, [this]() {
            QString failure;
            try {
                worker_->api().admin_send("POST", "/api/v1/admin/plugins/reload", "{}");
            } catch (const std::exception& err) {
                failure = QString::fromLocal8Bit(err.what());
            }
            QMetaObject::invokeMethod(this, [this, failure]() {
                if (!failure.isEmpty()) {
                    QMessageBox::warning(this, tr("Ether"), failure);
                }
                load_all();
            });
        });
    });

    for (const auto& value : plugins) {
        const QJsonObject p = value.toObject();
        const QString kind = p["kind"].toString();
        auto* line = new QFrame{container_};
        line->setStyleSheet(
            "QFrame { background: #FFFFFF; border: 1px solid #F0E6DB; border-radius: 8px; }");
        auto* row = new QHBoxLayout{line};
        row->setContentsMargins(12, 8, 12, 8);
        row->setSpacing(12);
        auto* name = new QLabel{
            QString{"%1  (v%2)"}.arg(p["name"].toString()).arg(p["version"].toInt()), line};
        auto* kind_lbl = new QLabel{kind, line};
        kind_lbl->setStyleSheet("font-family: monospace; color: #7A6B63; border: none;");
        auto* status = new QLabel{p["enabled"].toBool() ? tr("enabled") : tr("DISABLED"), line};
        status->setStyleSheet(p["enabled"].toBool() ? "color: #166534; border: none;"
                                                    : "color: #991b1b; font-weight: 600; "
                                                      "border: none;");
        auto* toggle = new QPushButton{p["enabled"].toBool() ? tr("Disable") : tr("Enable"), line};
        toggle->setMaximumWidth(96);
        row->addWidget(name);
        row->addWidget(kind_lbl);
        row->addStretch(1);
        row->addWidget(status);
        row->addWidget(toggle);
        plugins_body_->addWidget(line);

        connect(
            toggle, &QPushButton::clicked, this, [this, kind, enabled = p["enabled"].toBool()]() {
                const QJsonObject patch{{"enabled", !enabled}};
                QMetaObject::invokeMethod(worker_, [this, kind, patch]() {
                    QString failure;
                    try {
                        worker_->api().admin_send(
                            "PATCH", "/api/v1/admin/plugins/" + kind.toStdString(),
                            QString::fromUtf8(QJsonDocument{patch}.toJson(QJsonDocument::Compact))
                                .toStdString());
                    } catch (const std::exception& err) {
                        failure = QString::fromLocal8Bit(err.what());
                    }
                    QMetaObject::invokeMethod(this, [this, failure]() {
                        if (!failure.isEmpty()) {
                            QMessageBox::warning(this, tr("Ether"), failure);
                        }
                        load_all();
                    });
                });
            });
    }
}

void AdminPage::show_audit(const QByteArray& body) {
    clear_layout(audit_body_);
    const QJsonArray rows = QJsonDocument::fromJson(body).array();
    auto* table = new QTableWidget{static_cast<int>(rows.size()), 4, container_};
    table->setHorizontalHeaderLabels({tr("When"), tr("Actor"), tr("Action"), tr("Target")});
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    table->verticalHeader()->setVisible(false);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setWordWrap(false);
    table->setAlternatingRowColors(true);
    for (int i = 0; i < rows.size(); ++i) {
        const QJsonObject r = rows[i].toObject();
        table->setItem(i, 0,
                       new QTableWidgetItem{r["created_at"].toString().replace('T', ' ').left(19)});
        table->setItem(i, 1, new QTableWidgetItem{r["actor_email"].toString()});
        table->setItem(i, 2, new QTableWidgetItem{r["action"].toString()});
        table->setItem(i, 3, new QTableWidgetItem{r["target"].toString()});
    }
    audit_body_->addWidget(table);
}
