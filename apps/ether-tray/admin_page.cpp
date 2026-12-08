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

} // namespace

AdminPage::AdminPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    container_ = new QWidget{this};
    root_layout_ = new QVBoxLayout{container_};
    root_layout_->setContentsMargins(0, 0, 0, 0);
    root_layout_->setSpacing(14);

    scroll_ = new QScrollArea{this};
    scroll_->setWidgetResizable(true);
    scroll_->setWidget(container_);
    scroll_->setStyleSheet("QScrollArea { border: none; background: transparent; }");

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
    while (QLayoutItem* item = root_layout_->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
    auto* title = new QLabel{tr("Admin"), container_};
    title->setObjectName("page-title");
    root_layout_->addWidget(title);
    admin_get("/api/v1/admin/stats", &AdminPage::show_stats);
    admin_get("/api/v1/admin/users", &AdminPage::show_users);
    admin_get("/api/v1/admin/plugins", &AdminPage::show_plugins);
    admin_get("/api/v1/admin/audit?limit=100", &AdminPage::show_audit);
    root_layout_->addStretch(1);
}

void AdminPage::show_stats(const QByteArray& body) {
    const QJsonObject stats = QJsonDocument::fromJson(body).object();
    auto* grid = new QGridLayout{};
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
            "QFrame { background: #FFFBF7; border: 1px solid #EADFD5; border-radius: 10px; }");
        auto* lay = new QVBoxLayout{box};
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
    auto* wrap = new QWidget{container_};
    wrap->setLayout(grid);
    root_layout_->insertWidget(1, wrap);
}

void AdminPage::show_users(const QByteArray& body) {
    const QJsonArray users = QJsonDocument::fromJson(body).array();
    auto* table = new QTableWidget{static_cast<int>(users.size()), 5, container_};
    table->setHorizontalHeaderLabels({tr("Email"), tr("Role"), tr("Quota (GiB)"), tr("Used"), ""});
    table->horizontalHeader()->setStretchLastSection(false);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setWordWrap(false);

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
        row->setContentsMargins(2, 2, 2, 2);
        row->setSpacing(4);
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
                QString error;
                try {
                    worker_->api().admin_send(
                        "PATCH", "/api/v1/admin/users/" + uid.toStdString(),
                        QString::fromUtf8(QJsonDocument{patch}.toJson(QJsonDocument::Compact))
                            .toStdString());
                } catch (const std::exception& err) {
                    error = QString::fromLocal8Bit(err.what());
                }
                QMetaObject::invokeMethod(this, [this, error]() {
                    if (!error.isEmpty()) {
                        QMessageBox::warning(this, tr("Ether"), error);
                    }
                    load_all();
                });
            });
        });
        connect(
            toggle, &QPushButton::clicked, this, [this, uid, disabled = u["disabled"].toBool()]() {
                const QJsonObject patch{{"disabled", !disabled}};
                QMetaObject::invokeMethod(worker_, [this, uid, patch]() {
                    QString error;
                    try {
                        worker_->api().admin_send(
                            "PATCH", "/api/v1/admin/users/" + uid.toStdString(),
                            QString::fromUtf8(QJsonDocument{patch}.toJson(QJsonDocument::Compact))
                                .toStdString());
                    } catch (const std::exception& err) {
                        error = QString::fromLocal8Bit(err.what());
                    }
                    QMetaObject::invokeMethod(this, [this, error]() {
                        if (!error.isEmpty()) {
                            QMessageBox::warning(this, tr("Ether"), error);
                        }
                        load_all();
                    });
                });
            });
    }
    auto* wrap = new QWidget{container_};
    auto* lay = new QVBoxLayout{wrap};
    lay->setContentsMargins(0, 0, 0, 0);
    auto* heading = new QLabel{tr("Users"), wrap};
    heading->setObjectName("hint");
    lay->addWidget(heading);
    lay->addWidget(table);
    root_layout_->insertWidget(2, wrap);
}

void AdminPage::show_plugins(const QByteArray& body) {
    const QJsonArray plugins = QJsonDocument::fromJson(body).array();
    auto* wrap = new QWidget{container_};
    auto* lay = new QVBoxLayout{wrap};
    lay->setContentsMargins(0, 0, 0, 0);

    auto* head = new QWidget{wrap};
    auto* head_lay = new QHBoxLayout{head};
    head_lay->setContentsMargins(0, 0, 0, 0);
    auto* heading = new QLabel{tr("Plugins"), head};
    heading->setObjectName("hint");
    auto* reload_btn = new QPushButton{tr("Reload all"), head};
    head_lay->addWidget(heading, 1);
    head_lay->addWidget(reload_btn);
    lay->addWidget(head);

    connect(reload_btn, &QPushButton::clicked, this, [this]() {
        QMetaObject::invokeMethod(worker_, [this]() {
            QString error;
            try {
                worker_->api().admin_send("POST", "/api/v1/admin/plugins/reload", "{}");
            } catch (const std::exception& err) {
                error = QString::fromLocal8Bit(err.what());
            }
            QMetaObject::invokeMethod(this, [this, error]() {
                if (!error.isEmpty()) {
                    QMessageBox::warning(this, tr("Ether"), error);
                }
                load_all();
            });
        });
    });

    for (const auto& value : plugins) {
        const QJsonObject p = value.toObject();
        const QString kind = p["kind"].toString();
        auto* row = new QWidget{wrap};
        auto* row_lay = new QHBoxLayout{row};
        row_lay->setContentsMargins(0, 4, 0, 4);
        row_lay->setSpacing(10);
        auto* name = new QLabel{
            QString{"%1  (v%2)"}.arg(p["name"].toString()).arg(p["version"].toInt()), row};
        auto* kind_lbl = new QLabel{kind, row};
        kind_lbl->setStyleSheet("font-family: monospace; color: #7A6B63;");
        auto* status = new QLabel{p["enabled"].toBool() ? tr("enabled") : tr("DISABLED"), row};
        status->setStyleSheet(p["enabled"].toBool() ? "color: #166534;"
                                                    : "color: #991b1b; font-weight: 600;");
        auto* toggle = new QPushButton{p["enabled"].toBool() ? tr("Disable") : tr("Enable"), row};
        row_lay->addWidget(name);
        row_lay->addWidget(kind_lbl);
        row_lay->addStretch(1);
        row_lay->addWidget(status);
        row_lay->addWidget(toggle);
        lay->addWidget(row);

        connect(
            toggle, &QPushButton::clicked, this, [this, kind, enabled = p["enabled"].toBool()]() {
                const QJsonObject patch{{"enabled", !enabled}};
                QMetaObject::invokeMethod(worker_, [this, kind, patch]() {
                    QString error;
                    try {
                        worker_->api().admin_send(
                            "PATCH", "/api/v1/admin/plugins/" + kind.toStdString(),
                            QString::fromUtf8(QJsonDocument{patch}.toJson(QJsonDocument::Compact))
                                .toStdString());
                    } catch (const std::exception& err) {
                        error = QString::fromLocal8Bit(err.what());
                    }
                    QMetaObject::invokeMethod(this, [this, error]() {
                        if (!error.isEmpty()) {
                            QMessageBox::warning(this, tr("Ether"), error);
                        }
                        load_all();
                    });
                });
            });
    }
    root_layout_->insertWidget(3, wrap);
}

void AdminPage::show_audit(const QByteArray& body) {
    const QJsonArray rows = QJsonDocument::fromJson(body).array();
    auto* table = new QTableWidget{static_cast<int>(rows.size()), 4, container_};
    table->setHorizontalHeaderLabels({tr("When"), tr("Actor"), tr("Action"), tr("Target")});
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setWordWrap(false);
    for (int i = 0; i < rows.size(); ++i) {
        const QJsonObject r = rows[i].toObject();
        table->setItem(i, 0,
                       new QTableWidgetItem{r["created_at"].toString().replace('T', ' ').left(19)});
        table->setItem(i, 1, new QTableWidgetItem{r["actor_email"].toString()});
        table->setItem(i, 2, new QTableWidgetItem{r["action"].toString()});
        table->setItem(i, 3, new QTableWidgetItem{r["target"].toString()});
    }
    auto* wrap = new QWidget{container_};
    auto* lay = new QVBoxLayout{wrap};
    lay->setContentsMargins(0, 0, 0, 0);
    auto* heading = new QLabel{tr("Audit log"), wrap};
    heading->setObjectName("hint");
    lay->addWidget(heading);
    lay->addWidget(table);
    root_layout_->insertWidget(4, wrap);
}
