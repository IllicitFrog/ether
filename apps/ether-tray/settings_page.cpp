#include "settings_page.hpp"

#include "worker.hpp"

#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

namespace {

// Settings rows read best narrow: the action button stays beside its row.
constexpr int kContentWidth = 620;

QWidget* card(const QString& title, QWidget* parent) {
    auto* frame = new QFrame{parent};
    frame->setStyleSheet(
        "QFrame { background: #FFFBF7; border: 1px solid #EADFD5; border-radius: 10px; }");
    auto* lay = new QVBoxLayout{frame};
    lay->setContentsMargins(14, 12, 14, 12);
    lay->setSpacing(8);
    auto* head = new QLabel{title, frame};
    head->setStyleSheet("font-weight: 600; font-size: 15px; border: none;");
    lay->addWidget(head);
    return frame;
}

} // namespace

SettingsPage::SettingsPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    container_ = new QWidget{this};
    container_->setMaximumWidth(kContentWidth);
    root_layout_ = new QVBoxLayout{container_};
    root_layout_->setContentsMargins(0, 0, 0, 0);
    root_layout_->setSpacing(14);

    scroll_ = new QScrollArea{this};
    scroll_->setWidgetResizable(true);
    scroll_->setWidget(container_);
    scroll_->setStyleSheet("QScrollArea { border: none; background: transparent; }");
    scroll_->setAlignment(Qt::AlignTop | Qt::AlignLeft);

    auto* outer = new QVBoxLayout{this};
    outer->setContentsMargins(0, 0, 0, 0);
    outer->addWidget(scroll_);
}

void SettingsPage::reload() {
    load_content();
}

void SettingsPage::load_content() {
    while (QLayoutItem* item = root_layout_->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
    auto* title = new QLabel{tr("Settings"), container_};
    title->setObjectName("page-title");
    root_layout_->addWidget(title);

    // --- account: change password ------------------------------------------
    auto* account = card(tr("Account — change password"), container_);
    auto* account_lay = static_cast<QVBoxLayout*>(account->layout());
    auto* hint = new QLabel{tr("Changing your password signs out every other session."), account};
    hint->setStyleSheet("color: #7A6B63; border: none;");
    hint->setWordWrap(true);
    account_lay->addWidget(hint);

    auto* form = new QFormLayout{};
    form->setLabelAlignment(Qt::AlignLeft);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    auto* current = new QLineEdit{account};
    auto* next = new QLineEdit{account};
    auto* confirm = new QLineEdit{account};
    for (QLineEdit* edit : {current, next, confirm}) {
        edit->setEchoMode(QLineEdit::Password);
        edit->setClearButtonEnabled(true);
    }
    form->addRow(tr("Current password"), current);
    form->addRow(tr("New password (8+ characters)"), next);
    form->addRow(tr("Repeat new password"), confirm);
    auto* pw_status = new QLabel{account};
    pw_status->setStyleSheet("color: #7A6B63; border: none;");
    pw_status->setWordWrap(true);
    auto* submit = new QPushButton{tr("Change password"), account};
    submit->setMaximumWidth(180);
    form->addRow(QString{}, submit);
    form->addRow(QString{}, pw_status);
    account_lay->addLayout(form);
    root_layout_->addWidget(account);

    connect(submit, &QPushButton::clicked, this, [this, current, next, confirm, pw_status]() {
        if (next->text() != confirm->text()) {
            pw_status->setText(tr("New passwords do not match"));
            return;
        }
        if (next->text().size() < 8) {
            pw_status->setText(tr("New password must be at least 8 characters"));
            return;
        }
        const std::string cur = current->text().toStdString();
        const std::string nxt = next->text().toStdString();
        pw_status->setText(tr("Changing…"));
        QMetaObject::invokeMethod(worker_, [this, cur, nxt, pw_status]() {
            QString failure;
            try {
                worker_->api().change_password(cur, nxt);
            } catch (const std::exception& err) {
                failure = QString::fromLocal8Bit(err.what());
            }
            QMetaObject::invokeMethod(this, [pw_status, failure]() {
                if (pw_status == nullptr) {
                    return; // page was rebuilt while the request was in flight
                }
                if (!failure.isEmpty()) {
                    pw_status->setText(failure);
                    return;
                }
                pw_status->setText(tr("Password changed — other sessions were signed out."));
            });
        });
        current->clear();
        next->clear();
        confirm->clear();
    });

    // --- spaces + deleted spaces: one worker round trip ---------------------
    QMetaObject::invokeMethod(worker_, [this]() {
        QString error;
        std::vector<ether::client::remote_space> spaces;
        std::vector<ether::client::api_client::deleted_space_row> deleted;
        try {
            spaces = worker_->api().list_spaces();
            deleted = worker_->api().deleted_spaces();
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error, spaces, deleted]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }

            auto* spaces_card = card(tr("Your spaces"), container_);
            auto* spaces_lay = static_cast<QVBoxLayout*>(spaces_card->layout());
            auto* spaces_hint = new QLabel{
                tr("Deleting keeps a space recoverable for the grace period."), spaces_card};
            spaces_hint->setStyleSheet("color: #7A6B63; border: none;");
            spaces_hint->setWordWrap(true);
            spaces_lay->addWidget(spaces_hint);
            if (spaces.empty()) {
                spaces_lay->addWidget(new QLabel{tr("No spaces yet."), spaces_card});
            }
            for (const auto& s : spaces) {
                auto* line = new QFrame{spaces_card};
                line->setStyleSheet(
                    "QFrame { background: #FFFFFF; border: 1px solid #F0E6DB; border-radius: "
                    "8px; }");
                auto* row = new QHBoxLayout{line};
                row->setContentsMargins(10, 6, 10, 6);
                row->setSpacing(12);
                auto* name = new QLabel{QString{"%1  ·  %2"}.arg(QString::fromStdString(s.name),
                                                                 QString::fromStdString(s.kind)),
                                        line};
                name->setStyleSheet("border: none;");
                auto* del = new QPushButton{tr("Delete"), line};
                del->setMaximumWidth(96);
                row->addWidget(name, 1);
                row->addWidget(del);
                spaces_lay->addWidget(line);
                const std::string sid = s.id;
                const QString sname = QString::fromStdString(s.name);
                connect(del, &QPushButton::clicked, this, [this, sid, sname]() {
                    if (QMessageBox::question(
                            this, tr("Ether"),
                            tr("Delete space “%1”?\nIt stays recoverable during the grace period.")
                                .arg(sname)) != QMessageBox::Yes) {
                        return;
                    }
                    QMetaObject::invokeMethod(worker_, [this, sid]() {
                        QString failure;
                        try {
                            worker_->api().delete_space(sid);
                        } catch (const std::exception& err) {
                            failure = QString::fromLocal8Bit(err.what());
                        }
                        QMetaObject::invokeMethod(this, [this, failure]() {
                            if (!failure.isEmpty()) {
                                QMessageBox::warning(this, tr("Ether"), failure);
                            }
                            load_content();
                        });
                    });
                });
            }
            root_layout_->addWidget(spaces_card);

            auto* deleted_card = card(tr("Recently deleted"), container_);
            auto* deleted_lay = static_cast<QVBoxLayout*>(deleted_card->layout());
            if (deleted.empty()) {
                auto* none =
                    new QLabel{tr("Nothing deleted within the grace period."), deleted_card};
                none->setStyleSheet("color: #7A6B63; border: none;");
                deleted_lay->addWidget(none);
            }
            for (const auto& row_data : deleted) {
                auto* line = new QFrame{deleted_card};
                line->setStyleSheet(
                    "QFrame { background: #FFFFFF; border: 1px solid #F0E6DB; border-radius: "
                    "8px; }");
                auto* row = new QHBoxLayout{line};
                row->setContentsMargins(10, 6, 10, 6);
                row->setSpacing(12);
                // Two chained arg() calls: arg(str, int) would bind the int to
                // fieldWidth of the single-QString overload, leaving %2 literal.
                auto* name = new QLabel{QString{"%1  ·  %2 day(s) left"}
                                            .arg(QString::fromStdString(row_data.name))
                                            .arg(row_data.days_left),
                                        line};
                name->setStyleSheet("border: none;");
                auto* restore = new QPushButton{tr("Restore"), line};
                restore->setMaximumWidth(96);
                row->addWidget(name, 1);
                row->addWidget(restore);
                deleted_lay->addWidget(line);
                const std::string sid = row_data.id;
                connect(restore, &QPushButton::clicked, this, [this, sid]() {
                    QMetaObject::invokeMethod(worker_, [this, sid]() {
                        QString failure;
                        try {
                            worker_->api().restore_space(sid);
                        } catch (const std::exception& err) {
                            failure = QString::fromLocal8Bit(err.what());
                        }
                        QMetaObject::invokeMethod(this, [this, failure]() {
                            if (!failure.isEmpty()) {
                                QMessageBox::warning(this, tr("Ether"), failure);
                            }
                            load_content();
                        });
                    });
                });
            }
            root_layout_->addWidget(deleted_card);
            // Stretch last: cards fill top-down, no gap can swallow them.
            root_layout_->addStretch(1);
        });
    });
}
