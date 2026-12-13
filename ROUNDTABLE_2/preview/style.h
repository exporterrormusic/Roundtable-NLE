#pragma once
constexpr auto theme = R"(
QWidget {color:#d1d3d6; background:#1e1e1e; font:12px "Segoe UI";}
QWidget#root, QSplitter, QSplitter::handle {background:#0d0e10;}
QSplitter::handle:hover {background:#367cbd;}
QWidget#top {background:#232323;}
QLabel, QCheckBox {background:transparent;}
QLabel#brand {color:#97caff; background:#15243a; font: bold 15px "Segoe UI"; border:1px solid #588dcc; border-radius:4px; padding:1px 4px;}
QLabel#sub {color:#a1a7b0;}
QLabel#time {color:#67b4ff; font:14px "Consolas";}
QLabel#h {font-weight:600;color:#eeeeef;}
QTabWidget::pane {border:1px solid #292b2d;top:-1px;}
QTabWidget[active=true]::pane {border:1px solid #4d95d7;}
QTabBar {background:#1e1e1e;}
QTabBar::tab {color:#b4b6bc;padding:5px 9px 5px 9px;margin:0 2px 1px 2px;border-bottom:2px solid transparent;}
QTabBar::tab:hover {background:#303237;}
QTabBar::tab:selected {color:white;border-color:#bcc1c8;}
QPushButton {border:1px solid transparent;background:transparent;padding:3px 7px;color:#c6c9cd;border-radius:2px;}
QPushButton:hover, QMenuBar::item:selected {background:#393c41;color:white;}
QPushButton:pressed, QPushButton:checked {color:#fff;background:#285282;}
QPushButton#rail {font:20px "Segoe MDL2 Assets"; color:#c6c9cd;}
QPushButton#rail:checked {background:#383b3f;border-left:2px solid #52aaff;color:white;}
QPushButton#mode {font:600 13px "Segoe UI";padding:8px 15px;border:0;border-bottom:2px solid transparent;border-radius:0;}
QPushButton#mode:checked {color:#83bdff;border-color:#61abff; background:#222a34;}
QPushButton#transport {font: 15px "Segoe UI Symbol";padding:3px 9px;}
QPushButton#action {border:1px solid #61656b; padding:4px 10px;}
QPushButton#action:hover {border-color:#81bfff;}
QPushButton:focus, QComboBox:focus, QSpinBox:focus, QLineEdit:focus {border:1px solid #6baef8;}
QLineEdit,QSpinBox,QComboBox {background:#151618; border:1px solid #383a3f;padding:3px 6px;border-radius:2px;}
QSpinBox {color:#74baff;font:13px "Consolas";}
QSpinBox#number {background:transparent; border:1px solid transparent; color:#67b6ff; padding:2px 5px;}
QSpinBox#number:hover,QSpinBox#number:focus {background:#141518; border-color:#567693;}
QListWidget {outline:none;border:0;background:#1e1e1e;alternate-background-color:#232426;}
QListWidget::item {padding:4px 7px;border-bottom:1px solid #171819;}
QListWidget::item:selected {background:#304965;color:white;}
QListWidget::item:hover:!selected {background:#333539;}
QScrollBar:vertical {width:10px;background:#191a1c;}
QScrollBar::handle:vertical {background:#4e5055;min-height:20px;border-radius:3px;}
QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical {height:0;}
QMenuBar {background:transparent;spacing:1px;}
QMenuBar::item {padding:4px 7px;background:transparent;}
QMenu {border:1px solid #484b50;background:#282a2e;padding:4px;}
QMenu::item {padding:5px 24px 5px 12px;}
QMenu::item:selected {background:#30527b;}
QFrame#section {background:#2b2c2f;border-top:1px solid #3a3b3e;border-bottom:1px solid #171819;}
QSlider::groove:horizontal {height:3px;background:#505359;}
QSlider::handle:horizontal {background:#c6cad0;width:10px;margin:-4px 0;border-radius:2px;}
QSlider::sub-page:horizontal {background:#569eeb;}
)";
