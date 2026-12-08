#pragma once

#include <QWidget>

#include <ether/client/api.hpp>

#include <vector>

class QLabel;
class QTextBrowser;
class SyncWorker;

// Native message board: threads and replies with markdown bodies, rendered by
// QTextBrowser::setMarkdown. Mirrors the web board view.
class BoardPage : public QWidget {
    Q_OBJECT

  public:
    explicit BoardPage(SyncWorker* worker, QWidget* parent = nullptr);

    void open_space(const QString& space_id, const QString& space_name);

  private:
    void load_posts();
    void show_thread(const QString& post_id);
    void render_threads();
    void render_thread();
    void post(bool reply);

    SyncWorker* worker_;
    QString space_id_;
    QString space_name_;
    QString thread_id_; // empty = thread list
    std::vector<ether::client::remote_post> posts_;
    QLabel* title_{nullptr};
    QTextBrowser* body_{nullptr};
};
