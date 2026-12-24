#include "sync_dialog.hpp"

#include <QDir>
#include <QSettings>

#include <QBrush>
#include <QColor>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPushButton>
#include <QStyledItemDelegate>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <ether/client/api.hpp>

namespace {

// Dropdown popups ignore stylesheet item rules under the desktop style, so
// the highlight pills are painted here: white card, dark text, warm-orange
// selection — nothing left for the system theme to swallow.
class pill_delegate final : public QStyledItemDelegate {
  public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter* painter, const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        const bool selected = (option.state & QStyle::State_Selected) != 0;
        const bool hovered = (option.state & QStyle::State_MouseOver) != 0;
        if (selected || hovered) {
            QPainterPath pill;
            pill.addRoundedRect(option.rect.adjusted(3, 1, -3, -1), 6, 6);
            painter->fillPath(pill, QColor{selected ? "#F5B673" : "#FBE8D4"});
        }
        painter->setPen(QColor{"#2D1C15"});
        const QRect text_rect = option.rect.adjusted(12, 0, -12, 0);
        painter->drawText(text_rect, Qt::AlignVCenter | Qt::AlignLeft,
                          option.fontMetrics.elidedText(index.data().toString(), Qt::ElideRight,
                                                        text_rect.width()));
        painter->restore();
    }
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override {
        return {qMax(option.rect.width(), 120), 32};
    }
};

// Pin palette roles on an item view: Base/Text for the card, Highlight for
// the selection — the parts the system palette otherwise decides.
void pin_item_colors(QAbstractItemView* view) {
    QPalette card = view->palette();
    card.setColor(QPalette::Base, QColor{"#FFFFFF"});
    card.setColor(QPalette::Text, QColor{"#2D1C15"});
    card.setColor(QPalette::Highlight, QColor{"#F5B673"});
    card.setColor(QPalette::HighlightedText, QColor{"#2D1C15"});
    view->setPalette(card);
}

} // namespace

SyncDialog::SyncDialog(const QString& host, const QString& port, const QString& token, bool tls,
                       QWidget* parent)
    : QDialog{parent}, host_{host}, port_{port}, token_{token}, tls_{tls} {
    setWindowTitle(tr("Folder sync"));
    resize(700, 380);

    tree_ = new QTreeWidget{this};
    tree_->setColumnCount(5);
    tree_->setHeaderLabels(
        {tr("Space"), tr("Folder"), tr("Direction"), tr("Status"), tr("Last pass")});
    tree_->setRootIsDecorated(false);
    tree_->header()->setStretchLastSection(false);
    tree_->header()->resizeSection(0, 150);
    tree_->header()->resizeSection(1, 190);
    tree_->header()->resizeSection(2, 80);
    tree_->header()->resizeSection(3, 130);
    tree_->header()->setSectionResizeMode(4, QHeaderView::Stretch);
    // Selection color from the palette, not the system theme: clicking a
    // space highlights orange with dark text, consistently.
    pin_item_colors(tree_);

    auto* add = new QPushButton(tr("Add space folder…"), this);
    auto* remove = new QPushButton(tr("Unbind"), this);
    remove->setObjectName("ghost");
    pause_button_ = new QPushButton(tr("Pause syncing"), this);
    pause_button_->setObjectName("ghost");
    pause_button_->setCheckable(true);
    auto* sync_now = new QPushButton(tr("Sync now"), this);
    auto* close = new QPushButton(tr("Close"), this);
    close->setObjectName("ghost");

    auto* buttons = new QHBoxLayout{};
    buttons->addWidget(add);
    buttons->addWidget(remove);
    buttons->addStretch(1);
    buttons->addWidget(pause_button_);
    buttons->addWidget(sync_now);
    buttons->addWidget(close);

    auto* layout = new QVBoxLayout{this};
    layout->addWidget(tree_, 1);
    layout->addSpacing(8);
    layout->addLayout(buttons);

    connect(add, &QPushButton::clicked, this, &SyncDialog::add_binding);
    connect(remove, &QPushButton::clicked, this, [this]() {
        QTreeWidgetItem* selected = tree_->currentItem();
        if (selected == nullptr) {
            return;
        }
        emit unbind_requested(selected->data(0, Qt::UserRole).toString());
    });
    connect(pause_button_, &QPushButton::toggled, this, [this](bool paused) {
        pause_button_->setText(paused ? tr("Resume syncing") : tr("Pause syncing"));
        emit pause_toggled(paused);
    });
    connect(sync_now, &QPushButton::clicked, this, &SyncDialog::sync_now_requested);
    connect(close, &QPushButton::clicked, this, &QDialog::close);
}

void SyncDialog::refresh_bindings(const QJsonObject& state) {
    const bool paused = state["paused"].toBool();
    if (pause_button_->isChecked() != paused) {
        pause_button_->blockSignals(true);
        pause_button_->setChecked(paused);
        pause_button_->setText(paused ? tr("Resume syncing") : tr("Pause syncing"));
        pause_button_->blockSignals(false);
    }
    tree_->clear();
    bound_ids_.clear();
    bound_folders_.clear();
    for (const auto& value : state["bindings"].toArray()) {
        const QJsonObject binding = value.toObject();
        QString status;
        if (!binding["error"].toString().isEmpty()) {
            status = tr("error: %1").arg(binding["error"].toString());
        } else if (binding["busy"].toBool()) {
            status = tr("syncing…");
        } else {
            status = tr("up to date (%1↑ %2↓)")
                         .arg(static_cast<int>(binding["pushed"].toDouble()))
                         .arg(static_cast<int>(binding["pulled"].toDouble()));
        }
        auto* row = new QTreeWidgetItem{tree_};
        row->setText(0, binding["space_name"].toString());
        row->setText(1, binding["folder"].toString());
        row->setText(2, binding["direction"].toString());
        row->setText(3, status);
        row->setText(4, binding["last_pass"].toString());
        row->setToolTip(3, tr("%1 chunks uploaded, %2 deduplicated")
                               .arg(static_cast<int>(binding["uploaded"].toDouble()))
                               .arg(static_cast<int>(binding["deduped"].toDouble())));
        row->setData(0, Qt::UserRole, binding["space_id"].toString());
        bound_ids_.insert(binding["space_id"].toString());
        bound_folders_.insert(QDir{binding["folder"].toString()}.absolutePath());
        if (!binding["error"].toString().isEmpty()) {
            row->setForeground(3, QBrush{QColor{"#D92B2B"}});
        }
    }
}

void SyncDialog::add_binding() {
    ether::client::api_client api{host_.toStdString(), port_.toStdString(), tls_, false};
    // Honor the certificate pin captured at sign-in, like every other
    // client this app builds.
    QSettings settings;
    const QString pin = settings.value("pin." + host_ + ":" + port_).toString();
    if (!pin.isEmpty()) {
        api.set_pinned_cert(pin.toStdString());
    }
    api.set_token(token_.toStdString());
    std::vector<ether::client::remote_space> spaces;
    try {
        spaces = api.list_spaces();
    } catch (const std::exception& err) {
        QMessageBox::warning(this, tr("Ether"), QString::fromLocal8Bit(err.what()));
        return;
    }
    QStringList names;
    bool syncable = false;
    for (const auto& space : spaces) {
        // Only folder-shaped kinds make sense on disk; board, calendar,
        // recipe and feed spaces are database-backed pages, not file trees.
        // Audio counts: its tracks ride the node tree like any other file.
        if (space.kind != "files" && space.kind != "gallery" && space.kind != "office" &&
            space.kind != "diagrams" && space.kind != "audio") {
            continue;
        }
        syncable = true;
        // Already bound: re-binding one space to two folders would just fight
        // itself, so the picker skips it.
        if (bound_ids_.contains(QString::fromStdString(space.id))) {
            continue;
        }
        names << QString::fromStdString(space.name);
    }
    if (names.isEmpty()) {
        QMessageBox::information(
            this, tr("Bind a space"),
            syncable ? tr("Every syncable space already has a folder — unbind one first.")
                     : tr("No syncable spaces yet — folder sync covers files, gallery, "
                          "office, diagrams and audio spaces."));
        return;
    }
    QDialog picker{this};
    picker.setWindowTitle(tr("Bind a space"));
    auto* box = new QVBoxLayout{&picker};
    box->addWidget(new QLabel{tr("Space"), &picker});
    auto* combo = new QComboBox{&picker};
    combo->addItems(names);
    // Direction mirrors ctl.toml pairs: read-only sources (a mounted media
    // share, say) want push, mirrors that must never push want pull.
    box->addWidget(new QLabel{tr("Direction"), &picker});
    auto* direction = new QComboBox{&picker};
    direction->addItem(tr("Both ways"), "both");
    direction->addItem(tr("Push only — upload local changes"), "push");
    direction->addItem(tr("Pull only — download server changes"), "pull");
    // Delegate-painted pills + pinned palette: the popup is white with dark
    // text and an orange selection on every theme (QSS item rules are
    // ignored by the desktop style — verified with an offscreen grab).
    auto* view = combo->view();
    pin_item_colors(view);
    view->setMouseTracking(true);
    view->setItemDelegate(new pill_delegate{view});
    auto* buttons = new QDialogButtonBox{QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &picker};
    connect(buttons, &QDialogButtonBox::accepted, &picker, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &picker, &QDialog::reject);
    box->addWidget(combo);
    box->addWidget(direction);
    box->addWidget(buttons);
    if (picker.exec() != QDialog::Accepted || combo->currentText().isEmpty()) {
        return;
    }
    const QString chosen = combo->currentText();
    const QString folder = QFileDialog::getExistingDirectory(this, tr("Folder to sync"));
    if (folder.isEmpty()) {
        return;
    }
    // Two spaces syncing one directory would push each other's files back and
    // forth forever; an already-bound root is refused outright.
    if (bound_folders_.contains(QDir{folder}.absolutePath())) {
        QMessageBox::warning(this, tr("Bind a space"),
                             tr("That folder is already syncing a space — pick another one."));
        return;
    }
    for (const auto& space : spaces) {
        if (QString::fromStdString(space.name) == chosen) {
            emit bind_requested(QString::fromStdString(space.id), chosen, folder,
                                direction->currentData().toString());
            return;
        }
    }
}
