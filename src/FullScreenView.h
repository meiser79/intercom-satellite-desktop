#pragma once

#include <QImage>
#include <QPoint>
#include <QWidget>

#include "Theme.h"

class Engine;
class QLabel;
class QPushButton;
class QTimer;

namespace Pictures {
/** Where the label's picture is, centered in it; the whole label without one. */
QRect shown(const QLabel *label);
/** Puts `self` into the bottom right corner of `inside`, `margin` away from its edges. */
void corner(QWidget *self, const QRect &inside, int margin);
}  // namespace Pictures

/**
 * A video call over the whole screen: the other side's picture as large as it fits, this
 * computer's camera in the corner of it, and the call screen's controls along the bottom. They
 * hide, with the pointer, when the mouse rests. Escape, a double click or its button returns to
 * the call screen; it closes by itself when the call ends or no picture is left. Space held down
 * talks, as on the call screen.
 */
class FullScreenView : public QWidget {
    Q_OBJECT
public:
    explicit FullScreenView(QWidget *parent);
    void setEngine(Engine *engine);
    void setColors(const Theme::Colors &colors);
    /** Whether the call has a picture to show in full screen. */
    static bool possible(const Engine *engine);
    /** Opens on the screen of the window `over`. */
    void enter(QWidget *over);
    void leave();
    /** What changed in the call: closes when there is no picture left. */
    void render();

protected:
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void changeEvent(QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    void showFar(const QImage &image);
    void showSelf(const QImage &image);
    void place();
    void watchMouse();
    void showControls(bool show);
    void tintIcons();
    void showTalking();

    Engine *engine = nullptr;
    Theme::Colors colors;
    QLabel *far, *self, *note;
    QWidget *bar;
    QPushButton *talk, *pushToTalk, *mute, *camera, *end, *exit;
    QTimer *mouse;
    QPoint lastPointer;
    qint64 movedAt = 0;
    /** Whether Space talks: in a call, push-to-talk on, with a microphone. */
    bool canTalk = false;
    QImage farImage, selfImage;
};
