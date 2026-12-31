#include "share_picker.hpp"

#include <QGuiApplication>
#include <QHBoxLayout>
#include <QPushButton>
#include <QVBoxLayout>

#include <QWindowCapture>

#include "tray_theme.h"

SharePicker::SharePicker(QWidget* parent) : QDialog{parent} {
    setWindowTitle(tr("Share"));
    setStyleSheet(tray_theme::style_sheet());
    setModal(true);

    list_ = new QListWidget{this};

    // Monitors first: the common case, one tap.
    const auto screens = QGuiApplication::screens();
    if (!screens.isEmpty()) {
        auto* section = new QListWidgetItem{tr("Screens"), list_};
        section->setFlags(Qt::NoItemFlags);
        for (QScreen* screen : screens) {
            auto* item = new QListWidgetItem{tr("%1 · %2×%3")
                                                 .arg(screen->name(),
                                                      QString::number(screen->size().width()),
                                                      QString::number(screen->size().height())),
                                             list_};
            item->setData(Qt::UserRole, QStringLiteral("screen"));
            item->setData(Qt::UserRole + 1, QVariant::fromValue(screen));
        }
    }

    const auto windows = QWindowCapture::capturableWindows();
    if (!windows.isEmpty()) {
        auto* section = new QListWidgetItem{tr("Windows"), list_};
        section->setFlags(Qt::NoItemFlags);
        for (const auto& window : windows) {
            auto* item = new QListWidgetItem{window.description(), list_};
            item->setData(Qt::UserRole, QStringLiteral("window"));
            item->setData(Qt::UserRole + 1, QVariant::fromValue(window));
        }
    } else {
        auto* note = new QListWidgetItem{tr("No capturable windows right now."), list_};
        note->setFlags(Qt::NoItemFlags);
    }

    auto* cancel = new QPushButton{tr("Cancel"), this};
    auto* share = new QPushButton{tr("Share"), this};
    share->setProperty("variant", "primary");
    share->setEnabled(false);
    auto* row = new QHBoxLayout;
    row->setSpacing(8);
    row->addStretch(1);
    row->addWidget(cancel);
    row->addWidget(share);

    const auto box = new QVBoxLayout{this};
    box->setContentsMargins(16, 14, 16, 14);
    box->setSpacing(10);
    box->addWidget(list_, 1);
    box->addLayout(row);
    resize(380, 420);

    connect(list_, &QListWidget::currentRowChanged, this,
            [share](int current) { share->setEnabled(current >= 0); });
    connect(list_, &QListWidget::itemDoubleClicked, this, &QDialog::accept);
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(share, &QPushButton::clicked, this, &QDialog::accept);
}

std::optional<ShareChoice> SharePicker::pick(QWidget* parent) {
    SharePicker dialog{parent};
    if (dialog.exec() != QDialog::Accepted) {
        return std::nullopt;
    }
    const auto* item = dialog.list_->currentItem();
    if (item == nullptr) {
        return std::nullopt;
    }
    ShareChoice choice;
    choice.is_screen = item->data(Qt::UserRole).toString() == QStringLiteral("screen");
    if (choice.is_screen) {
        choice.screen = item->data(Qt::UserRole + 1).value<QScreen*>();
    } else {
        choice.window = item->data(Qt::UserRole + 1).value<QCapturableWindow>();
    }
    return choice;
}
