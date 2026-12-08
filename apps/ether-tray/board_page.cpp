#include "board_page.hpp"

#include "worker.hpp"

#include <QDateTime>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTextBrowser>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace {

QString ago(const QString& created_at) {
    const QDateTime when = QDateTime::fromString(created_at, Qt::ISODateWithMs);
    if (!when.isValid()) {
        return created_at;
    }
    const qint64 seconds = when.secsTo(QDateTime::currentDateTimeUtc());
    if (seconds < 60) {
        return QObject::tr("just now");
    }
    if (seconds < 3600) {
        return QObject::tr("%n minute(s) ago", "", static_cast<int>(seconds / 60));
    }
    if (seconds < 86400) {
        return QObject::tr("%n hour(s) ago", "", static_cast<int>(seconds / 3600));
    }
    return when.date().toString(Qt::TextDate);
}

const ether::client::remote_post* find_thread(const std::vector<ether::client::remote_post>& posts,
                                              const std::string& id) {
    for (const auto& post : posts) {
        if (!post.parent_id.has_value() && post.id == id) {
            return &post;
        }
    }
    return nullptr;
}

} // namespace

BoardPage::BoardPage(SyncWorker* worker, QWidget* parent) : QWidget{parent}, worker_{worker} {
    auto* outer = new QVBoxLayout{this};
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(10);

    auto* head = new QWidget{this};
    auto* head_lay = new QHBoxLayout{head};
    head_lay->setContentsMargins(0, 0, 0, 0);
    head_lay->setSpacing(10);
    title_ = new QLabel{tr("Message board"), head};
    title_->setObjectName("page-title");
    auto* new_thread = new QPushButton{tr("New thread"), head};
    auto* reply_btn = new QPushButton{tr("Reply"), head};
    new_thread->setObjectName("ghost");
    reply_btn->setObjectName("ghost");
    head_lay->addWidget(title_, 1);
    head_lay->addWidget(reply_btn);
    head_lay->addWidget(new_thread);
    outer->addWidget(head);

    body_ = new QTextBrowser{this};
    body_->setOpenExternalLinks(true);
    body_->setStyleSheet("QTextBrowser { background: #FFFFFF; border: 1px solid #F0E2D6;"
                         " border-radius: 10px; padding: 10px; }");
    outer->addWidget(body_, 1);

    connect(new_thread, &QPushButton::clicked, this, [this]() { post(false); });
    connect(reply_btn, &QPushButton::clicked, this, [this]() {
        if (!thread_id_.isEmpty()) {
            post(true);
        }
    });
    // anchor clicks carry the thread id for navigation.
    connect(body_, &QTextBrowser::anchorClicked, this, [this](const QUrl& url) {
        if (url.scheme() != "ether" || url.host() != "thread") {
            return;
        }
        const QString target = url.path().mid(1);
        if (target == "back") {
            thread_id_.clear();
            render_threads();
        } else {
            show_thread(target);
        }
    });
}

void BoardPage::open_space(const QString& space_id, const QString& space_name) {
    space_id_ = space_id;
    space_name_ = space_name;
    title_->setText(space_name_);
    thread_id_.clear();
    load_posts();
}

void BoardPage::load_posts() {
    const std::string sid = space_id_.toStdString();
    QMetaObject::invokeMethod(worker_, [this, sid]() {
        QString error;
        std::vector<ether::client::remote_post> posts;
        try {
            posts = worker_->api().list_posts(sid);
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error, posts]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }
            posts_ = std::move(posts);
            if (thread_id_.isEmpty()) {
                render_threads();
            } else {
                render_thread();
            }
        });
    });
}

void BoardPage::render_threads() {
    QString html;
    for (const auto& post : posts_) {
        if (post.parent_id.has_value()) {
            continue;
        }
        const auto replies = static_cast<int>(std::count_if(
            posts_.begin(), posts_.end(), [&post](const ether::client::remote_post& reply) {
                return reply.parent_id.has_value() && *reply.parent_id == post.id;
            }));
        html += QString("<h3><a href=\"ether://thread/%2\">%1</a></h3>"
                        "<p>%3 · %4 · %5</p><hr>")
                    .arg(QString::fromStdString(post.title).toHtmlEscaped(),
                         QString::fromStdString(post.id),
                         QString::fromStdString(post.author_email).toHtmlEscaped(),
                         ago(QString::fromStdString(post.created_at)),
                         tr("%n reply/replies", "", replies));
    }
    if (html.isEmpty()) {
        html = tr("<p><i>No threads yet — start the first conversation.</i></p>");
    }
    body_->setHtml(html);
}

void BoardPage::show_thread(const QString& post_id) {
    thread_id_ = post_id;
    render_thread();
}

void BoardPage::render_thread() {
    const auto* thread = find_thread(posts_, thread_id_.toStdString());
    if (thread == nullptr) {
        thread_id_.clear();
        render_threads();
        return;
    }
    // Bodies are HTML from the rich editor: thread body, then every reply.
    QString html = tr("<p><a href=\"ether://thread/back\">← All threads</a></p>"
                      "<h2>%1</h2><p><i>by %2 · %3</i></p><div>%4</div><hr>")
                       .arg(QString::fromStdString(thread->title).toHtmlEscaped(),
                            QString::fromStdString(thread->author_email).toHtmlEscaped(),
                            ago(QString::fromStdString(thread->created_at)),
                            QString::fromStdString(thread->body));
    for (const auto& post : posts_) {
        if (post.parent_id.has_value() && *post.parent_id == thread->id) {
            html += tr("<p><i>by %1 · %2</i></p><div>%3</div><hr>")
                        .arg(QString::fromStdString(post.author_email).toHtmlEscaped(),
                             ago(QString::fromStdString(post.created_at)),
                             QString::fromStdString(post.body));
        }
    }
    html += tr("<p><i>Use “Reply” above to respond.</i></p>");
    body_->setHtml(html);
}

void BoardPage::post(bool reply) {
    QString title;
    if (!reply || thread_id_.isEmpty()) {
        bool ok = false;
        title = QInputDialog::getText(this, tr("New thread"), tr("Title"), QLineEdit::Normal,
                                      QString{}, &ok);
        if (!ok || title.trimmed().isEmpty()) {
            return;
        }
        thread_id_.clear();
    }
    bool ok = false;
    const QString body = QInputDialog::getMultiLineText(this, reply ? tr("Reply") : tr("Message"),
                                                        tr("Message"), QString{}, &ok);
    if (!ok || body.trimmed().isEmpty()) {
        return;
    }
    const std::string sid = space_id_.toStdString();
    const std::optional<std::string> parent =
        (reply && !thread_id_.isEmpty()) ? std::optional<std::string>{thread_id_.toStdString()}
                                         : std::nullopt;
    const std::string title_text = title.toStdString();
    const std::string body_text = body.toStdString();
    QMetaObject::invokeMethod(worker_, [this, sid, parent, title_text, body_text]() {
        QString error;
        try {
            worker_->api().create_post(sid, body_text, parent, title_text);
        } catch (const std::exception& err) {
            error = QString::fromLocal8Bit(err.what());
        }
        QMetaObject::invokeMethod(this, [this, error]() {
            if (!error.isEmpty()) {
                QMessageBox::warning(this, tr("Ether"), error);
                return;
            }
            load_posts();
        });
    });
}
