#include "notes_dialog.hpp"

#include <QComboBox>
#include <QDate>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QScrollArea>
#include <QSplitter>
#include <QVBoxLayout>

#include <algorithm>

#include "tray_theme.h"

namespace {

// Same semantics as the chat dialog's short_time: "21:04" today, "12-11
// 21:04" older, from the server's "2026-12-13 21:04:55.123-06".
QString short_time(const std::string& created_at) {
    const QString raw = QString::fromStdString(created_at);
    const QString date = raw.section(' ', 0, 0);
    const QString time = raw.section(' ', 1, 1).section(':', 0, 1);
    const QDate today = QDate::currentDate();
    if (date == today.toString(QStringLiteral("yyyy-MM-dd"))) {
        return time;
    }
    const QStringList yearless = date.split('-').mid(1);
    return QStringLiteral("%1 %2").arg(yearless.join('-'), time);
}

} // namespace

NotesDialog::NotesDialog(ether::client::api_client& api, QWidget* parent)
    : QWidget{parent, Qt::Window}, api_{api} {
    setStyleSheet(tray_theme::style_sheet());
    setWindowTitle(tr("Ether notes"));
    resize(860, 560);
    const auto box = new QVBoxLayout{this};
    box->setContentsMargins(10, 10, 10, 10);
    box->setSpacing(8);

    space_box_ = new QComboBox;
    space_box_->setMinimumContentsLength(24);
    space_box_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    connect(space_box_, &QComboBox::currentIndexChanged, this, [this](int) { load_cards(); });
    const auto head = new QHBoxLayout;
    head->addWidget(space_box_);
    head->addStretch(1);
    box->addLayout(head);

    cards_list_ = new QListWidget;
    connect(cards_list_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (const auto* item = cards_list_->item(row); item != nullptr) {
            selected_id_ = item->data(Qt::UserRole).toString();
        } else {
            selected_id_.clear();
        }
        show_card();
    });

    // The card pane carries the white rounded-card look, like the web's
    // note card and the chat's message card.
    title_ = new QLabel;
    title_->setProperty("role", "cardTitle");
    title_->setWordWrap(true);
    meta_ = new QLabel;
    meta_->setProperty("role", "muted");
    hint_ = new QLabel;
    hint_->setProperty("role", "muted");
    hint_->setWordWrap(true);
    error_ = new QLabel;
    error_->setProperty("role", "error");
    error_->setWordWrap(true);
    error_->hide();
    lines_layout_ = new QVBoxLayout;
    lines_layout_->setContentsMargins(0, 0, 0, 0);
    lines_layout_->setSpacing(6);
    lines_layout_->addStretch(1);
    auto* lines_container = new QWidget;
    lines_container->setLayout(lines_layout_);
    lines_scroll_ = new QScrollArea;
    lines_scroll_->setWidget(lines_container);
    lines_scroll_->setWidgetResizable(true);
    composer_ = new QLineEdit;
    composer_->setPlaceholderText(tr("Add a line…"));
    connect(composer_, &QLineEdit::returnPressed, this, [this]() { commit_line(); });

    auto* card = new QWidget;
    card->setObjectName(QStringLiteral("paneCard"));
    const auto card_box = new QVBoxLayout{card};
    card_box->setContentsMargins(14, 12, 14, 12);
    card_box->setSpacing(6);
    card_box->addWidget(title_);
    card_box->addWidget(meta_);
    card_box->addWidget(hint_);
    card_box->addWidget(lines_scroll_, 1);
    card_box->addWidget(error_);
    card_box->addWidget(composer_);

    const auto split = new QSplitter;
    split->setHandleWidth(1);
    split->addWidget(cards_list_);
    split->addWidget(card);
    split->setStretchFactor(0, 0);
    split->setStretchFactor(1, 1);
    split->setSizes({280, 560});
    box->addWidget(split, 1);
}

void NotesDialog::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    load_spaces();
}

QString NotesDialog::current_sid() const {
    return space_box_ != nullptr && space_box_->currentIndex() >= 0
               ? space_box_->currentData().toString()
               : QString{};
}

const ether::client::note* NotesDialog::current_note() const {
    for (const auto& card : cards_) {
        if (QString::fromStdString(card.id) == selected_id_) {
            return &card;
        }
    }
    return nullptr;
}

// Notes spaces owned by the caller plus ones shared with them; list_spaces()
// is owned-only, so the shared-with-me entries merge in. Node shares are a
// files-space concept, and federated registry rows (no grant_id) name spaces
// the local routes cannot serve — both skip.
void NotesDialog::load_spaces() {
    const QString previous = current_sid();
    spaces_.clear();
    try {
        for (auto& space : api_.list_spaces()) {
            if (space.kind == "notes") {
                spaces_.push_back(
                    {QString::fromStdString(space.id), QString::fromStdString(space.name)});
            }
        }
    } catch (const std::exception&) {
        // transient: the next open retries
    }
    try {
        for (auto& entry : api_.shared_with_me()) {
            if (entry.space_kind != "notes" || entry.node_id.has_value() ||
                entry.grant_id.empty()) {
                continue;
            }
            const QString sid = QString::fromStdString(entry.space_id);
            const bool known =
                std::any_of(spaces_.begin(), spaces_.end(),
                            [&sid](const space_pick& pick) { return pick.sid == sid; });
            if (!known) {
                spaces_.push_back({sid, QStringLiteral("%1 — %2").arg(
                                            QString::fromStdString(entry.space_name),
                                            QString::fromStdString(entry.owner_username))});
            }
        }
    } catch (const std::exception&) {
        // transient: the next open retries
    }
    space_box_->blockSignals(true);
    space_box_->clear();
    for (const auto& space : spaces_) {
        space_box_->addItem(space.label, space.sid);
    }
    const int restore = space_box_->findData(previous);
    space_box_->setCurrentIndex(restore >= 0 ? restore : (spaces_.empty() ? -1 : 0));
    space_box_->setVisible(!spaces_.empty());
    space_box_->blockSignals(false);
    load_cards();
}

void NotesDialog::load_cards() {
    cards_.clear();
    const QString sid = current_sid();
    if (!sid.isEmpty()) {
        try {
            cards_ = api_.list_notes(sid.toStdString());
        } catch (const std::exception& err) {
            error_->setText(QString::fromUtf8(err.what()));
            error_->show();
        }
    }
    cards_list_->blockSignals(true);
    cards_list_->clear();
    for (const auto& card : cards_) {
        QString label = QString::fromStdString(card.title);
        if (card.pinned) {
            label.prepend(QStringLiteral("📌 "));
        }
        auto* item = new QListWidgetItem(label, cards_list_);
        item->setData(Qt::UserRole, QString::fromStdString(card.id));
    }
    int restore = -1;
    for (int i = 0; i < cards_list_->count(); i += 1) {
        if (cards_list_->item(i)->data(Qt::UserRole).toString() == selected_id_) {
            restore = i;
            break;
        }
    }
    if (restore < 0 && cards_list_->count() > 0) {
        restore = 0;
    }
    cards_list_->blockSignals(false);
    // Selection first (the currentRowChanged handler would render too, but
    // signals were blocked during the rebuild), then always re-render: the
    // first load lands here with nothing selected yet.
    if (restore >= 0) {
        selected_id_ = cards_list_->item(restore)->data(Qt::UserRole).toString();
        cards_list_->setCurrentRow(restore);
    } else {
        selected_id_.clear();
    }
    show_card();
}

// One card pane: title, meta line, read-only line rows with the author tag
// on foreign lines (the web's `foreign` treatment), composer when editable.
void NotesDialog::show_card() {
    while (QLayoutItem* item = lines_layout_->takeAt(0)) {
        if (item->widget() != nullptr) {
            item->widget()->deleteLater();
        }
        delete item;
    }
    const ether::client::note* card = current_note();
    if (card == nullptr) {
        title_->hide();
        meta_->hide();
        lines_scroll_->hide();
        composer_->hide();
        hint_->setText(spaces_.empty()
                           ? tr("No notes spaces yet — create one in the web app, or ask for "
                                "a share.")
                           : tr("Pick a note card"));
        hint_->show();
        return;
    }
    hint_->hide();
    title_->setText(QString::fromStdString(card->title));
    title_->show();
    const std::string editor = card->edited_by.has_value() ? *card->edited_by : card->author;
    meta_->setText(
        tr("edited by %1 · %2").arg(QString::fromStdString(editor), short_time(card->updated_at)));
    meta_->show();
    // The teardown above also removed the closing stretch; restore it before
    // the rows so they hug the top (and insertWidget's before-the-stretch
    // index stays honest) instead of stretching to fill the viewport.
    lines_layout_->addStretch(1);
    const QString card_author = QString::fromStdString(card->author);
    for (const auto& line : card->lines) {
        auto* row = new QWidget;
        // The transparency rule for card children only reaches two levels;
        // scroll-area rows live deeper and would paint cream otherwise.
        row->setObjectName(QStringLiteral("noteLineRow"));
        auto* row_layout = new QHBoxLayout{row};
        row_layout->setContentsMargins(0, 0, 0, 0);
        row_layout->setSpacing(8);
        auto* text = new QLabel{QString::fromStdString(line.text)};
        text->setWordWrap(true);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse);
        row_layout->addWidget(text, 1);
        const QString author = QString::fromStdString(line.author);
        if (author != card_author) {
            // Lines keep whoever wrote them — mark the ones the card author
            // did not write, like the web's foreign lines.
            auto* tag = new QLabel{tr("- %1").arg(author)};
            tag->setProperty("role", "muted");
            row_layout->addWidget(tag);
        }
        lines_layout_->insertWidget(lines_layout_->count() - 1, row);
    }
    lines_scroll_->show();
    composer_->setVisible(card->can_edit);
}

void NotesDialog::commit_line() {
    const QString sid = current_sid();
    const ether::client::note* card = current_note();
    const QString text = composer_->text();
    if (sid.isEmpty() || card == nullptr || !card->can_edit || text.isEmpty()) {
        return;
    }
    std::string body;
    for (const auto& line : card->lines) {
        body += line.text;
        body += '\n';
    }
    body += text.toStdString();
    try {
        // The server's response is authoritative for per-line authorship, so
        // the model takes it whole and everything re-renders from it.
        const auto updated = api_.update_note(sid.toStdString(), card->id, card->title, body);
        composer_->clear();
        selected_id_ = QString::fromStdString(updated.id);
        error_->hide();
        load_cards();
    } catch (const std::exception& err) {
        error_->setText(QString::fromUtf8(err.what()));
        error_->show();
    }
}
