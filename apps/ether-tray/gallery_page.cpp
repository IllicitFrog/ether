#include "gallery_page.hpp"

#include "worker.hpp"

#include <QGridLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPixmap>
#include <QScrollArea>
#include <QVBoxLayout>

namespace {

QString day_label(const QString& iso) {
    const QDate date = QDate::fromString(iso.left(10), "yyyy-MM-dd");
    return date.isValid() ? QLocale{}.toString(date, QLocale::LongFormat) : QObject::tr("Undated");
}

} // namespace

GalleryPage::GalleryPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    auto* title = new QLabel{tr("Gallery"), this};
    title->setObjectName("page-title");

    grid_ = new QGridLayout{};
    grid_->setSpacing(10);
    grid_box_ = new QWidget{this};
    grid_box_->setLayout(grid_);

    scroll_ = new QScrollArea{this};
    scroll_->setWidgetResizable(true);
    scroll_->setWidget(grid_box_);
    scroll_->setStyleSheet("QScrollArea { border: none; background: transparent; }");

    auto* layout = new QVBoxLayout{this};
    layout->addWidget(title);
    layout->addWidget(scroll_, 1);
}

void GalleryPage::open_space(const QString& space_id, const QString& space_name) {
    space_id_ = space_id;
    space_name_ = space_name;
    findChild<QLabel*>()->setText(space_name);
    load_photos();
}

void GalleryPage::load_photos() {
    if (space_id_.isEmpty()) {
        return;
    }
    const QString sid = space_id_;
    QMetaObject::invokeMethod(worker_, [this, sid]() {
        QString error;
        QJsonArray photos;
        try {
            for (const auto& photo : worker_->api().list_photos(sid.toStdString())) {
                photos.append(QJsonObject{
                    {"node_id", QString::fromStdString(photo.node_id)},
                    {"name", QString::fromStdString(photo.name)},
                    {"taken_at", QString::fromStdString(photo.taken_at)},
                    {"width", photo.width},
                    {"height", photo.height},
                });
            }
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error, photos]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }
            while (QLayoutItem* child = grid_->takeAt(0)) {
                delete child->widget();
                delete child;
            }
            QString last_day;
            int row = 0;
            int column = 0;
            constexpr int kColumns = 5;
            for (const auto& value : photos) {
                const QJsonObject photo = value.toObject();
                const QString day = day_label(photo["taken_at"].toString());
                if (day != last_day) {
                    auto* heading = new QLabel{day, grid_box_};
                    heading->setObjectName("hint");
                    grid_->addWidget(heading, row, 0, 1, kColumns);
                    ++row;
                    column = 0;
                    last_day = day;
                }
                auto* cell = new QLabel{grid_box_};
                cell->setFixedSize(160, 160);
                cell->setAlignment(Qt::AlignCenter);
                cell->setText(tr("…"));
                cell->setStyleSheet("QLabel { background: #F0E6DB; border-radius: 10px; }");
                cell->setToolTip(photo["name"].toString());
                grid_->addWidget(cell, row, column);
                column = (column + 1) % kColumns;
                if (column == 0) {
                    ++row;
                }
                fetch_thumb(photo["node_id"].toString().toStdString(), cell);
            }
            grid_->setRowStretch(row + 1, 1);
        });
    });
}

void GalleryPage::fetch_thumb(const std::string& node_id, QLabel* cell) {
    QMetaObject::invokeMethod(worker_, [this, node_id, cell]() {
        std::vector<std::byte> bytes;
        try {
            bytes = worker_->api().thumbnail(node_id, 256);
        } catch (const std::exception&) {
            return; // the cell keeps its placeholder
        }
        QPixmap pixmap;
        pixmap.loadFromData(reinterpret_cast<const uchar*>(bytes.data()),
                            static_cast<uint>(bytes.size()), "JPEG");
        QMetaObject::invokeMethod(this, [cell, pixmap]() {
            if (pixmap.isNull()) {
                return;
            }
            cell->setText(QString{});
            cell->setPixmap(pixmap.scaled(cell->size(), Qt::KeepAspectRatioByExpanding,
                                          Qt::SmoothTransformation));
        });
    });
}
