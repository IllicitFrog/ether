#pragma once

// The web app's palette as a Qt stylesheet, shared by the native dialogs so
// the tray reads like the same product (cream background, white cards, warm
// orange accents; bubble colors match .dm-bubble in the web theme).

#include <QString>

namespace tray_theme {

inline const char* style_sheet() {
    return R"QSS(
QWidget {
  background: #faf5f0;
  color: #2d1c15;
  font-size: 14px;
}
QLineEdit, QComboBox, QSpinBox {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  border-radius: 8px;
  padding: 6px 10px;
  selection-background-color: #fdeee6;
  selection-color: #2d1c15;
}
QLineEdit:focus, QComboBox:focus {
  border-color: #ff8340;
}
QComboBox::drop-down { border: none; width: 22px; }
QComboBox QAbstractItemView {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  selection-background-color: #efe4da;
  selection-color: #2d1c15;
}
QPushButton {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  border-radius: 8px;
  padding: 6px 14px;
}
QPushButton:hover { background: #f5ece4; }
QPushButton:pressed { background: #efe4da; }
QPushButton:disabled { color: #b99a8a; background: #f5ece4; }
QPushButton[variant="primary"] {
  background: #e35336;
  color: #ffffff;
  border: none;
  font-weight: 600;
}
QPushButton[variant="primary"]:hover { background: #c74126; }
QPushButton[variant="primary"]:pressed { background: #a83417; }
QPushButton[variant="primary"]:disabled { background: #f0d9d0; color: #ffffff; }
QPushButton[variant="danger"] { color: #d92b2b; }
/* The composer's send button (web .dm-send): a fully round primary pill. */
QPushButton[shape="pill"] { border-radius: 18px; padding: 9px 13px; }
QListWidget, QTreeWidget {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  border-radius: 10px;
  padding: 4px;
}
QListWidget::item, QTreeWidget::item {
  padding: 7px 9px;
  border-radius: 7px;
  color: #2d1c15;
}
QListWidget::item:hover, QTreeWidget::item:hover { background: #f5ece4; }
QListWidget::item:selected, QTreeWidget::item:selected {
  background: #efe4da;
  color: #2d1c15;
}
QTreeWidget::branch { background: #ffffff; }
QHeaderView::section {
  background: #faf5f0;
  border: none;
  border-bottom: 1px solid #f0e2d6;
  padding: 6px 8px;
  color: #8a7365;
  font-weight: 600;
}
QSplitter::handle { background: #f0e2d6; width: 1px; }
QLabel { background: transparent; }
QLabel[role="muted"] { color: #8a7365; }
QLabel[role="error"] { color: #991b1b; }
QLabel[role="header"] {
  color: #8a7365;
  font-size: 13px;
  font-weight: 600;
}
QLabel[role="sender"] { color: #c74126; font-weight: 700; font-size: 12px; }
QLabel[role="time"] { color: #9e8a7c; font-size: 11.5px; }
QFrame[role="bubble"] {
  background: #f5ece4;
  border-radius: 14px 14px 14px 4px;
}
QFrame[role="bubbleMine"] {
  background: #fdeee6;
  border-radius: 14px 14px 4px 14px;
}
/* Attachment chip inside a bubble: white like the web's dm-att-file. */
QFrame[role="fileChip"] {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  border-radius: 10px;
}
QScrollArea { border: none; background: transparent; }
QScrollArea > QWidget > QWidget { background: transparent; }
/* The chat message card and the notes/contacts detail card (ids beat the
   transparency rule above). */
QWidget#msgsCard,
QWidget#paneCard {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  border-radius: 10px;
}
/* Bubble rows and pane children are direct children of a card: clear their
   inherited cream background so the card stays continuous behind them. */
QWidget#msgsCard > QWidget,
QWidget#paneCard > QWidget {
  background: transparent;
}
/* Contact rows ride the list's item widgets: keep the white list (and its
   selection highlight) visible behind them. */
QListWidget > QWidget > QWidget {
  background: transparent;
}
QWidget#noteLineRow {
  background: transparent;
}
QLabel[role="cardTitle"] {
  font-size: 16px;
  font-weight: 600;
}
QLabel[role="rowName"] {
  font-weight: 600;
}
QScrollBar:vertical {
  background: transparent;
  width: 9px;
  margin: 2px;
}
QScrollBar::handle:vertical {
  background: #e0d0c2;
  border-radius: 4px;
  min-height: 30px;
}
QScrollBar::handle:vertical:hover { background: #cbb8a6; }
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
QScrollBar:horizontal {
  background: transparent;
  height: 9px;
  margin: 2px;
}
QScrollBar::handle:horizontal {
  background: #e0d0c2;
  border-radius: 4px;
  min-width: 30px;
}
QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0; }
QToolTip {
  background: #2d1c15;
  color: #f3e4da;
  border: none;
  padding: 4px 8px;
}
/* Qt QSS turns any radius past half the box into square corners, so pills
   and circles spell out exact half-size radii instead of 999px. */
QToolButton[role="jump"] {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  border-radius: 13px;
  padding: 4px 12px;
  color: #8a7365;
  font-weight: 600;
}
QToolButton[role="jump"]:hover {
  border-color: #ff8340;
  color: #2d1c15;
}
QToolButton[role="jump"][lit="true"] {
  background: #ff8340;
  border-color: #ff8340;
  color: #ffffff;
}
/* Transparent icon buttons (web .icon-btn): header and composer controls. */
QToolButton[role="iconBtn"] {
  background: transparent;
  border: none;
  border-radius: 8px;
  padding: 0;
}
QToolButton[role="iconBtn"]:hover { background: #f5ece4; }
QToolButton[role="iconBtn"][on="true"] { background: #fdeee6; }
/* Round call controls (web .call-ctl); [on] is the muted/off state and
   [kind="danger"] the filled hang-up. */
QToolButton[role="callCtl"] {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  border-radius: 19px;
  padding: 0;
}
QToolButton[role="callCtl"]:hover { background: #f5ece4; border-color: #ff8340; }
QToolButton[role="callCtl"]:pressed { background: #efe4da; }
/* Lit media controls fill with the accent so the state reads at a glance;
   idle stays a white circle with a soft-ink glyph. */
QToolButton[role="callCtl"][on="true"] {
  background: #e35336;
  border-color: #e35336;
}
QToolButton[role="callCtl"][on="true"]:hover { background: #c74126; }
QToolButton[role="callCtl"][on="true"]:pressed { background: #a83417; }
QToolButton[role="callCtl"]:disabled { border-color: #f5ece4; }
QToolButton[role="callCtl"][kind="danger"] {
  background: #e35336;
  border: none;
}
QToolButton[role="callCtl"][kind="danger"]:hover { background: #c74126; }
QToolButton[role="callCtl"][kind="danger"]:pressed { background: #a83417; }
/* The incoming-call popup card (web toasts: white, orange left edge).
   Labels clear themselves via the global QLabel rule; never add a blanket
   child-background rule here — its ID beats the callCtl selectors and
   wipes the accept/decline buttons' fills. */
QFrame#ringCard {
  background: #ffffff;
  border: 1px solid #f0e2d6;
  border-left: 4px solid #ff8340;
  border-radius: 12px;
}
QLabel[role="badge"] { background: #fdeee6; border-radius: 21px; }
)QSS";
}

} // namespace tray_theme
