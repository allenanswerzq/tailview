#pragma once

// The remote screen in the window: the newest picture the decoder made,
// stretched over the item. The GPU draws it from where it decoded it, so a
// picture costs no memory of its own and no copying. Where that can't be, one
// in the computer's memory is handed to the GPU, and a window that isn't
// drawn with OpenGL gets it in RGB.

#include <QQuickItem>
#include <QSize>

#include "picture.h"

class RemotePicture : public QQuickItem {
    Q_OBJECT
    // The picture's own pixels; empty while there is none.
    Q_PROPERTY(QSize sourceSize READ sourceSize NOTIFY sourceSizeChanged)

public:
    explicit RemotePicture(QQuickItem *parent = nullptr);

    QSize sourceSize() const { return m_picture ? m_picture->size() : QSize(); }
    // The picture to show from now on, or none.
    void show(PicturePointer picture);

signals:
    void sourceSizeChanged();
    // How the pictures get to the screen, for the log: once, and again should
    // it change.
    void drawnFrom(const QString &where);

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;

private:
    enum class Way { None, Dmabuf, Upload, Image };

    PicturePointer m_picture;
    // How the node there is now draws.
    Way m_way = Way::None;
    // The GPU didn't take a picture as the decoder left it, or OpenGL one
    // from memory: it won't take the next either.
    bool m_dmabufs = true;
    bool m_uploads = true;
};

