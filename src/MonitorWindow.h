#pragma once

#include <QWidget>

#include "Theme.h"

class BabyMonitor;
class Engine;
class LevelMeter;
class QLabel;
class QPushButton;
class QTimer;
class Switch;

/**
 * The baby monitor in a window of its own, like the Android app's screen: the room, whether it
 * is quiet and since when, its level with the threshold to drag, and the buttons to play it
 * always, to talk into it, to stop the alarm and to stop listening. Closing the window keeps
 * listening; the tray brings it back.
 */
class MonitorWindow : public QWidget {
    Q_OBJECT
public:
    explicit MonitorWindow(Engine &engine, QWidget *parent = nullptr);
    void setColors(const Theme::Colors &colors);
    void render();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;

private:
    Engine &engine;
    BabyMonitor &monitor;
    Theme::Colors colors;
    QLabel *overline, *name, *status, *hint;
    LevelMeter *meter;
    Switch *always;
    QPushButton *talk, *silence, *stop;
    QTimer *ticker;
};
