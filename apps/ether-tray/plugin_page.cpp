#include "plugin_page.hpp"

#include "worker.hpp"

#include <QComboBox>
#include <QDialog>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPixmap>
#include <QPushButton>
#include <QScrollArea>
#include <QTextEdit>
#include <QVBoxLayout>

#include <filesystem>

namespace {

QString compact_json(const QJsonObject& obj) {
    return QString::fromUtf8(QJsonDocument{obj}.toJson(QJsonDocument::Compact));
}

} // namespace

PluginPage::PluginPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    container_ = new QWidget{this};
    root_layout_ = new QVBoxLayout{container_};
    root_layout_->setContentsMargins(0, 0, 0, 0);
    root_layout_->setSpacing(12);

    scroll_ = new QScrollArea{this};
    scroll_->setWidgetResizable(true);
    scroll_->setWidget(container_);
    scroll_->setStyleSheet("QScrollArea { border: none; background: transparent; }");

    auto* outer = new QVBoxLayout{this};
    outer->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(scroll_);
}

void PluginPage::open_space(const QString& space_id, const QString& space_name) {
    space_id_ = space_id;
    space_name_ = space_name;
    state_ = QJsonObject{};
    if (active_modal_) {
        active_modal_->close();
    }
    fetch_view();
}

void PluginPage::fetch_view() {
    if (space_id_.isEmpty()) {
        return;
    }
    const std::string sid = space_id_.toStdString();
    const std::string state_str = compact_json(state_).toStdString();
    QMetaObject::invokeMethod(worker_, [this, sid, state_str]() {
        QString error;
        QJsonObject resp;
        try {
            const std::string raw = worker_->api().plugin_view(sid, state_str);
            resp = QJsonDocument::fromJson(QByteArray::fromStdString(raw)).object();
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error, resp]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }
            if (resp["state"].isObject()) {
                state_ = resp["state"].toObject();
            }
            paint(resp["view"].toObject());
        });
    });
}

void PluginPage::dispatch_action(const QString& action, const QJsonObject& payload) {
    if (space_id_.isEmpty() || action.isEmpty()) {
        return;
    }
    const std::string sid = space_id_.toStdString();
    const std::string act = action.toStdString();
    const std::string pl = compact_json(payload).toStdString();
    const std::string st = compact_json(state_).toStdString();
    QMetaObject::invokeMethod(worker_, [this, sid, act, pl, st]() {
        QString error;
        QJsonObject resp;
        try {
            const std::string raw = worker_->api().plugin_action(sid, act, pl, st);
            resp = QJsonDocument::fromJson(QByteArray::fromStdString(raw)).object();
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error, resp]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }
            if (resp["state"].isObject()) {
                state_ = resp["state"].toObject();
            }
            paint(resp["view"].toObject());
        });
    });
}

void PluginPage::paint(const QJsonObject& view) {
    if (active_modal_) {
        active_modal_->disconnect();
        active_modal_->close();
        active_modal_->deleteLater();
        active_modal_.clear();
    }
    while (QLayoutItem* item = root_layout_->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
    if (QWidget* built = render_node(view, container_)) {
        root_layout_->addWidget(built);
    }
    root_layout_->addStretch(1);
}

QWidget* PluginPage::render_node(const QJsonObject& node, QWidget* parent) {
    const QString type = node["type"].toString();

    if (type == "vstack") {
        auto* box = new QWidget{parent};
        auto* lay = new QVBoxLayout{box};
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(node["gap"].toInt(12));
        for (const auto& child : node["children"].toArray()) {
            if (QWidget* w = render_node(child.toObject(), box)) {
                lay->addWidget(w);
            }
        }
        return box;
    }

    if (type == "hstack") {
        auto* box = new QWidget{parent};
        auto* lay = new QHBoxLayout{box};
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(node["gap"].toInt(12));
        const QString align = node["align"].toString();
        const QJsonArray children = node["children"].toArray();
        for (int i = 0; i < children.size(); ++i) {
            if (QWidget* w = render_node(children[i].toObject(), box)) {
                lay->addWidget(w);
            }
            if (align == "between" && i + 1 < children.size()) {
                lay->addStretch(1);
            }
        }
        if (align != "between" && align != "end") {
            lay->addStretch(1);
        }
        return box;
    }

    if (type == "grid") {
        auto* box = new QWidget{parent};
        auto* grid = new QGridLayout{box};
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setSpacing(node["gap"].toInt(10));
        const int cols = std::max(1, node["cols"].toInt(5));
        int row = 0;
        int col = 0;
        for (const auto& child : node["children"].toArray()) {
            if (QWidget* w = render_node(child.toObject(), box)) {
                grid->addWidget(w, row, col);
                col = (col + 1) % cols;
                if (col == 0) {
                    ++row;
                }
            }
        }
        return box;
    }

    if (type == "section") {
        auto* box = new QWidget{parent};
        auto* lay = new QVBoxLayout{box};
        lay->setContentsMargins(0, 8, 0, 0);
        lay->setSpacing(8);
        if (!node["title"].toString().isEmpty()) {
            auto* heading = new QLabel{node["title"].toString(), box};
            heading->setObjectName("hint");
            lay->addWidget(heading);
        }
        for (const auto& child : node["children"].toArray()) {
            if (QWidget* w = render_node(child.toObject(), box)) {
                lay->addWidget(w);
            }
        }
        return box;
    }

    if (type == "card") {
        auto* frame = new QFrame{parent};
        frame->setStyleSheet(
            "QFrame { background: #FFFBF7; border: 1px solid #EADFD5; border-radius: 10px; }");
        auto* lay = new QVBoxLayout{frame};
        lay->setContentsMargins(14, 12, 14, 12);
        lay->setSpacing(6);
        if (!node["title"].toString().isEmpty()) {
            auto* title = new QLabel{node["title"].toString(), frame};
            title->setStyleSheet("font-weight: 600; font-size: 15px; border: none;");
            lay->addWidget(title);
        }
        if (!node["subtitle"].toString().isEmpty()) {
            auto* sub = new QLabel{node["subtitle"].toString(), frame};
            sub->setStyleSheet("color: #7A6B63; font-size: 12px; border: none;");
            lay->addWidget(sub);
        }
        for (const auto& child : node["children"].toArray()) {
            if (QWidget* w = render_node(child.toObject(), frame)) {
                lay->addWidget(w);
            }
        }
        const QString action = node["action"].toString();
        if (!action.isEmpty()) {
            auto* open_btn = new QPushButton{tr("Open"), frame};
            const QJsonObject payload = node["payload"].toObject();
            connect(open_btn, &QPushButton::clicked, this,
                    [this, action, payload]() { dispatch_action(action, payload); });
            lay->addWidget(open_btn, 0, Qt::AlignRight);
        }
        return frame;
    }

    if (type == "modal") {
        auto* dlg = new QDialog{this};
        dlg->setWindowTitle(node["title"].toString(tr("Details")));
        dlg->setMinimumWidth(460);
        auto* lay = new QVBoxLayout{dlg};
        lay->setSpacing(12);
        for (const auto& child : node["children"].toArray()) {
            if (QWidget* w = render_node(child.toObject(), dlg)) {
                lay->addWidget(w);
            }
        }
        const QString close_action = node["close_action"].toString("close_modal");
        connect(dlg, &QDialog::finished, this,
                [this, close_action](int) { dispatch_action(close_action, {}); });
        active_modal_ = dlg;
        dlg->show();
        return nullptr;
    }

    if (type == "text") {
        auto* lbl = new QLabel{node["value"].toString(), parent};
        lbl->setWordWrap(true);
        const QString variant = node["variant"].toString("body");
        if (variant == "title") {
            lbl->setObjectName("page-title");
        } else if (variant == "muted") {
            lbl->setObjectName("hint");
        } else if (variant == "code") {
            lbl->setStyleSheet("font-family: monospace; background: #F5ECE4; padding: 8px;");
        }
        return lbl;
    }

    if (type == "badge") {
        auto* lbl = new QLabel{node["label"].toString(), parent};
        lbl->setStyleSheet(
            "background: #F5B673; color: #2B1F1A; padding: 2px 8px; border-radius: 10px;");
        return lbl;
    }

    if (type == "img") {
        const std::string nid = node["node_id"].toString().toStdString();
        const int size = node["size"].toInt(256) == 1024 ? 1024 : 256;
        const QString action = node["action"].toString();
        if (node["aspect"].toString() == "square" && !action.isEmpty()) {
            auto* btn = new QPushButton{tr("…"), parent};
            btn->setFixedSize(160, 160);
            btn->setIconSize(QSize{156, 156});
            btn->setToolTip(node["alt"].toString());
            btn->setStyleSheet("QPushButton { background: #F0E6DB; border: none; border-radius: "
                               "10px; padding: 0; }");
            const QJsonObject payload = node["payload"].toObject();
            connect(btn, &QPushButton::clicked, this,
                    [this, action, payload]() { dispatch_action(action, payload); });
            fetch_thumb_button(nid, size, btn);
            return btn;
        }
        auto* lbl = new QLabel{tr("…"), parent};
        lbl->setAlignment(Qt::AlignCenter);
        lbl->setMinimumSize(320, 220);
        lbl->setStyleSheet("background: #F0E6DB; border-radius: 8px;");
        fetch_thumb_label(nid, size, lbl, QSize{420, 320});
        return lbl;
    }

    if (type == "kv") {
        auto* box = new QWidget{parent};
        auto* grid = new QGridLayout{box};
        grid->setContentsMargins(0, 0, 0, 0);
        int row = 0;
        for (const auto& entry : node["rows"].toArray()) {
            const QJsonObject r = entry.toObject();
            auto* k = new QLabel{r["key"].toString(), box};
            k->setStyleSheet("font-weight: 600; color: #7A6B63;");
            auto* v = new QLabel{r["value"].toString(), box};
            v->setTextInteractionFlags(Qt::TextSelectableByMouse);
            grid->addWidget(k, row, 0);
            grid->addWidget(v, row, 1);
            ++row;
        }
        return box;
    }

    if (type == "diff") {
        auto* edit = new QTextEdit{parent};
        edit->setReadOnly(true);
        QString html = "<pre style='font-family: monospace;'>";
        for (const auto& entry : node["lines"].toArray()) {
            const QJsonObject r = entry.toObject();
            const QString op = r["op"].toString("eq");
            const QString line = r["line"].toString().toHtmlEscaped();
            if (op == "add") {
                html += "<div style='background:#e3f7e8;color:#166534;'>+ " + line + "</div>";
            } else if (op == "del") {
                html += "<div style='background:#fde8e8;color:#991b1b;'>- " + line + "</div>";
            } else {
                html += "<div>  " + line + "</div>";
            }
        }
        html += "</pre>";
        edit->setHtml(html);
        return edit;
    }

    if (type == "empty") {
        auto* box = new QWidget{parent};
        auto* lay = new QVBoxLayout{box};
        lay->setAlignment(Qt::AlignCenter);
        auto* t = new QLabel{node["title"].toString(tr("Empty")), box};
        t->setStyleSheet("font-weight: 600; font-size: 16px;");
        t->setAlignment(Qt::AlignCenter);
        lay->addWidget(t);
        if (!node["subtitle"].toString().isEmpty()) {
            auto* s = new QLabel{node["subtitle"].toString(), box};
            s->setObjectName("hint");
            s->setAlignment(Qt::AlignCenter);
            lay->addWidget(s);
        }
        return box;
    }

    if (type == "button") {
        auto* btn = new QPushButton{node["label"].toString(tr("Action")), parent};
        const QString action = node["action"].toString();
        const QJsonObject payload = node["payload"].toObject();
        connect(btn, &QPushButton::clicked, this,
                [this, action, payload]() { dispatch_action(action, payload); });
        return btn;
    }

    if (type == "upload") {
        auto* btn = new QPushButton{node["label"].toString(tr("Upload")), parent};
        connect(btn, &QPushButton::clicked, this, &PluginPage::upload_files);
        return btn;
    }

    if (type == "form") {
        auto* frame = new QFrame{parent};
        frame->setStyleSheet(
            "QFrame { background: #FFFBF7; border: 1px solid #EADFD5; border-radius: 10px; }");
        auto* lay = new QVBoxLayout{frame};
        lay->setContentsMargins(14, 12, 14, 12);
        lay->setSpacing(8);
        for (const auto& child : node["children"].toArray()) {
            if (QWidget* w = render_node(child.toObject(), frame)) {
                lay->addWidget(w);
            }
        }
        auto* submit = new QPushButton{node["submit_label"].toString(tr("Submit")), frame};
        const QString action = node["action"].toString();
        const QJsonObject base_payload = node["payload"].toObject();
        connect(submit, &QPushButton::clicked, this, [this, frame, action, base_payload]() {
            QJsonObject payload = base_payload;
            for (auto* edit : frame->findChildren<QLineEdit*>()) {
                const QString name = edit->property("field_name").toString();
                if (!name.isEmpty()) {
                    payload[name] = edit->text();
                }
            }
            for (auto* edit : frame->findChildren<QTextEdit*>()) {
                const QString name = edit->property("field_name").toString();
                if (!name.isEmpty()) {
                    payload[name] = edit->toPlainText();
                }
            }
            for (auto* box : frame->findChildren<QComboBox*>()) {
                const QString name = box->property("field_name").toString();
                if (!name.isEmpty()) {
                    payload[name] = box->currentData().toString();
                }
            }
            dispatch_action(action, payload);
        });
        lay->addWidget(submit, 0, Qt::AlignRight);
        return frame;
    }

    if (type == "input") {
        auto* box = new QWidget{parent};
        auto* lay = new QVBoxLayout{box};
        lay->setContentsMargins(0, 0, 0, 0);
        if (!node["label"].toString().isEmpty()) {
            lay->addWidget(new QLabel{node["label"].toString(), box});
        }
        auto* edit = new QLineEdit{node["value"].toString(), box};
        edit->setPlaceholderText(node["placeholder"].toString());
        edit->setProperty("field_name", node["name"].toString());
        lay->addWidget(edit);
        return box;
    }

    if (type == "textarea") {
        auto* box = new QWidget{parent};
        auto* lay = new QVBoxLayout{box};
        lay->setContentsMargins(0, 0, 0, 0);
        if (!node["label"].toString().isEmpty()) {
            lay->addWidget(new QLabel{node["label"].toString(), box});
        }
        auto* edit = new QTextEdit{box};
        edit->setPlainText(node["value"].toString());
        edit->setPlaceholderText(node["placeholder"].toString());
        edit->setMaximumHeight(96);
        edit->setProperty("field_name", node["name"].toString());
        lay->addWidget(edit);
        return box;
    }

    if (type == "select") {
        auto* box = new QWidget{parent};
        auto* lay = new QVBoxLayout{box};
        lay->setContentsMargins(0, 0, 0, 0);
        if (!node["label"].toString().isEmpty()) {
            lay->addWidget(new QLabel{node["label"].toString(), box});
        }
        auto* combo = new QComboBox{box};
        combo->setProperty("field_name", node["name"].toString());
        const QString current = node["value"].toString();
        for (const auto& opt : node["options"].toArray()) {
            const QJsonObject o = opt.toObject();
            combo->addItem(o["label"].toString(o["value"].toString()), o["value"].toString());
            if (o["value"].toString() == current) {
                combo->setCurrentIndex(combo->count() - 1);
            }
        }
        lay->addWidget(combo);
        return box;
    }

    return new QLabel{tr("[unknown primitive: %1]").arg(type), parent};
}

void PluginPage::fetch_thumb_label(const std::string& node_id, int size, QPointer<QLabel> target,
                                   QSize fit) {
    QMetaObject::invokeMethod(worker_, [this, node_id, size, target, fit]() {
        std::vector<std::byte> bytes;
        try {
            bytes = worker_->api().thumbnail(node_id, size);
        } catch (const std::exception&) {
            return;
        }
        QPixmap pixmap;
        pixmap.loadFromData(reinterpret_cast<const uchar*>(bytes.data()),
                            static_cast<uint>(bytes.size()), "JPEG");
        QMetaObject::invokeMethod(this, [target, pixmap, fit]() {
            if (!target || pixmap.isNull()) {
                return;
            }
            target->setText(QString{});
            target->setPixmap(pixmap.scaled(fit, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        });
    });
}

void PluginPage::fetch_thumb_button(const std::string& node_id, int size,
                                    QPointer<QPushButton> target) {
    QMetaObject::invokeMethod(worker_, [this, node_id, size, target]() {
        std::vector<std::byte> bytes;
        try {
            bytes = worker_->api().thumbnail(node_id, size);
        } catch (const std::exception&) {
            return;
        }
        QPixmap pixmap;
        pixmap.loadFromData(reinterpret_cast<const uchar*>(bytes.data()),
                            static_cast<uint>(bytes.size()), "JPEG");
        QMetaObject::invokeMethod(this, [target, pixmap]() {
            if (!target || pixmap.isNull()) {
                return;
            }
            target->setText(QString{});
            target->setIcon(QIcon{
                pixmap.scaled(156, 156, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation)});
        });
    });
}

void PluginPage::upload_files() {
    const QStringList paths = QFileDialog::getOpenFileNames(this, tr("Upload files"));
    if (paths.isEmpty() || space_id_.isEmpty()) {
        return;
    }
    const std::string sid = space_id_.toStdString();
    QMetaObject::invokeMethod(worker_, [this, sid, paths]() {
        QString error;
        for (const QString& p : paths) {
            try {
                worker_->api().upload_file(std::filesystem::path{p.toStdString()}, sid,
                                           std::nullopt, std::nullopt, std::nullopt);
            } catch (const std::exception& err) {
                error = QString::fromLocal8Bit(err.what());
                break;
            }
        }
        QMetaObject::invokeMethod(this, [this, error]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
            }
            fetch_view();
        });
    });
}
