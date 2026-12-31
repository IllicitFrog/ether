#pragma once

// One vault-password prompt shape, shared by the chat and vault unlock
// flows: an intro line, a password + confirm row, and an error line whose
// height is reserved up front — a wrong attempt fills the label but must
// never reflow the dialog. The error label stays visible-but-empty; callers
// display failures with setText() and clear it with clear().

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>
#include <QWidget>

#include "tray_theme.h"

struct UnlockPrompt {
    QLabel* intro{nullptr};
    QLineEdit* password{nullptr};
    QPushButton* unlock{nullptr};
    QPushButton* dismiss{nullptr}; // nullptr unless dismiss_text given
    QLabel* error{nullptr};
};

inline QWidget* build_unlock_prompt(QWidget* parent, const QString& intro_text,
                                    const QString& unlock_text, const QString& dismiss_text,
                                    UnlockPrompt& out) {
    out.intro = new QLabel{intro_text, parent};
    out.intro->setWordWrap(true);
    out.password = new QLineEdit{parent};
    out.password->setEchoMode(QLineEdit::Password);
    out.password->setPlaceholderText(QObject::tr("Vault password"));
    out.unlock = new QPushButton{unlock_text, parent};
    out.unlock->setProperty("variant", "primary");
    out.unlock->setDefault(true);
    if (!dismiss_text.isEmpty()) {
        out.dismiss = new QPushButton{dismiss_text, parent};
    }
    out.error = new QLabel{parent};
    out.error->setProperty("role", "error");
    out.error->setWordWrap(true);
    out.error->setMinimumHeight(36); // room for two wrapped lines, always

    auto* content = new QWidget{parent};
    auto* box = new QVBoxLayout{content};
    box->setContentsMargins(0, 0, 0, 0);
    box->setSpacing(10);
    box->addWidget(out.intro);
    auto* row = new QHBoxLayout;
    row->setSpacing(8);
    row->addWidget(out.password, 1);
    row->addWidget(out.unlock);
    if (out.dismiss != nullptr) {
        row->addWidget(out.dismiss);
    }
    box->addLayout(row);
    box->addWidget(out.error);
    return content;
}
