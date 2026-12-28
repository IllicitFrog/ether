#pragma once

// Native notes window: notes-space line cards like the web. The tray reads
// and quick-adds — browsing cards and appending lines from a composer; card
// create/delete/pin stay in the web app. Bodies are plain text server-side
// (the server diffs lines by author), so no crypto rides this surface.

#include <QWidget>

#include <ether/client/api.hpp>

#include <vector>

class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QScrollArea;
class QVBoxLayout;

class NotesDialog : public QWidget {
    Q_OBJECT

  public:
    NotesDialog(ether::client::api_client& api, QWidget* parent = nullptr);

  protected:
    void showEvent(QShowEvent* event) override;

  private:
    void load_spaces();
    void load_cards();
    void show_card();
    // Composer Enter: PATCHes the whole card (existing title, kept lines,
    // plus the composer text); the response rewrites the local model.
    void commit_line();
    QString current_sid() const;
    const ether::client::note* current_note() const;

    ether::client::api_client& api_;
    // One selector row per notes space, owned and shared-with-me merged.
    struct space_pick {
        QString sid;
        QString label;
    };
    std::vector<space_pick> spaces_;
    std::vector<ether::client::note> cards_;
    QString selected_id_; // survives reloads, like the web's selection

    // widgets
    QComboBox* space_box_{nullptr};
    QListWidget* cards_list_{nullptr};
    QLabel* title_{nullptr};
    QLabel* meta_{nullptr};
    QLabel* hint_{nullptr};
    QLabel* error_{nullptr};
    QVBoxLayout* lines_layout_{nullptr};
    QScrollArea* lines_scroll_{nullptr};
    QLineEdit* composer_{nullptr};
};
