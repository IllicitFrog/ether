#pragma once

// Native contacts window: the address-book spaces' cards like the web's
// Contacts page — search, letter-grouped rows with linked-account presence,
// and a modal editor. Cards link to accounts through the merged people
// directory; "open chat" hands the link to the chat dialog.

#include <QTimer>
#include <QWidget>

#include <ether/client/api.hpp>

#include <functional>
#include <optional>
#include <vector>

class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;

class ContactsDialog : public QWidget {
    Q_OBJECT

  public:
    ContactsDialog(ether::client::api_client& api, QWidget* parent = nullptr);
    // MainWindow wires this: open the chat dialog on the contact's linked id.
    void set_open_chat(std::function<void(const QString& user_id)> callback);

  protected:
    void showEvent(QShowEvent* event) override;

  private:
    void load_spaces();
    void load_contacts();
    void render_rows();
    void load_people();
    // Modal name/org/emails/phones/address/birthday/notes/link form;
    // nullopt on cancel.
    std::optional<ether::client::contact_input>
    contact_form(const ether::client::contact_entry* existing);
    void new_contact();
    void edit_contact();
    void delete_contact();
    void open_chat();
    QString current_sid() const;
    // The selected contact, nullopt on headers / nothing selected.
    std::optional<ether::client::contact_entry> selected_contact() const;
    void update_new_btn();

    ether::client::api_client& api_;
    // One selector row per contacts space, owned and shared-with-me merged;
    // shared entries in viewer role cannot create (edit/delete gate per row).
    struct space_pick {
        QString sid;
        QString label;
        bool editable{true};
    };
    std::vector<space_pick> spaces_;
    std::vector<ether::client::contact_entry> contacts_;
    std::vector<ether::client::chat_person_info> people_;
    std::function<void(const QString&)> open_chat_cb_;
    QTimer search_debounce_;

    // widgets
    QComboBox* space_box_{nullptr};
    QLineEdit* search_{nullptr};
    QListWidget* rows_{nullptr};
    QLabel* hint_{nullptr};
    QLabel* error_{nullptr};
    QPushButton* new_btn_{nullptr};
    QPushButton* edit_btn_{nullptr};
    QPushButton* delete_btn_{nullptr};
    QPushButton* chat_btn_{nullptr};
};
