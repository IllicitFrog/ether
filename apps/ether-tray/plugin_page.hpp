#pragma once

#include <QJsonObject>
#include <QPointer>
#include <QWidget>

#include <string>

class SyncWorker;
class QScrollArea;
class QVBoxLayout;
class QDialog;
class QLabel;
class QPushButton;

// Generic declarative UI renderer for scrii plugins in Qt, mirroring the web
// client's plugin-view.ts primitive-for-primitive.
class PluginPage : public QWidget {
    Q_OBJECT

  public:
    PluginPage(SyncWorker* worker, QWidget* parent = nullptr);

    void open_space(const QString& space_id, const QString& space_name);

  private:
    void fetch_view();
    void dispatch_action(const QString& action, const QJsonObject& payload);
    void paint(const QJsonObject& view);
    QWidget* render_node(const QJsonObject& node, QWidget* parent);
    void fetch_thumb_label(const std::string& node_id, int size, QPointer<QLabel> target,
                           QSize fit);
    void fetch_thumb_button(const std::string& node_id, int size, QPointer<QPushButton> target);
    void upload_files();

    SyncWorker* worker_;
    QString space_id_;
    QString space_name_;
    QJsonObject state_;
    QScrollArea* scroll_{nullptr};
    QWidget* container_{nullptr};
    QVBoxLayout* root_layout_{nullptr};
    QPointer<QDialog> active_modal_;
};
