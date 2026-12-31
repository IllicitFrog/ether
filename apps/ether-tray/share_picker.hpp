#pragma once

// The share source picker, used on Windows and macOS (Linux skips it: the
// portal's own chooser lists monitors and windows when the stream opens).
// Qt enumerates capturable windows per platform under the hood.

#include <QCapturableWindow>
#include <QDialog>
#include <QListWidget>
#include <QScreen>

#include <optional>

struct ShareChoice {
    bool is_screen{true};
    QScreen* screen{nullptr};
    QCapturableWindow window;
};

class SharePicker : public QDialog {
  public:
    // Modal; nullopt on cancel.
    static std::optional<ShareChoice> pick(QWidget* parent);

  private:
    explicit SharePicker(QWidget* parent = nullptr);

    QListWidget* list_{nullptr};
};
