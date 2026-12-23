#pragma once

// The remote screen in the window: the newest picture the decoder made,
// stretched over the item. Where the desktop takes it as the GPU decoded it,
// it goes there on a surface of its own (PictureSurface), and this window
// draws nothing. Otherwise OpenGL draws it from where the GPU decoded it, or
// from a copy when it was decoded in the computer's memory, and a window drawn
// without OpenGL gets it in RGB.

#include <QQuickItem>
#include <QSize>

#include <memory>

#include "picture.h"

class PictureSurface;

class RemotePicture : public QQuickItem {
    Q_OBJECT
    // The picture's own pixels; empty while there is none.
    Q_PROPERTY(QSize sourceSize READ sourceSize NOTIFY sourceSizeChanged)
    // It is on a surface over the window: what goes over it can't be drawn in
    // the window.
    Q_PROPERTY(bool lifted READ lifted NOTIFY liftedChanged)

public:
    // Before the first window: has them all drawn without OpenGL where the
    // pictures don't need it.
    static void chooseDrawing();

    explicit RemotePicture(QQuickItem *parent = nullptr);
    ~RemotePicture() override;

    QSize sourceSize() const { return m_picture ? m_picture->size() : QSize(); }
    bool lifted() const { return m_way == Way::Surface; }
    // The picture to show from now on, or none.
    void show(PicturePointer picture);

signals:
    void sourceSizeChanged();
    void liftedChanged();
    // How the pictures get to the screen, for the log: once, and again should
    // it change.
    void drawnFrom(const QString &where);

protected:
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;
    void geometryChange(const QRectF &now, const QRectF &before) override;
    void itemChange(ItemChange change, const ItemChangeData &data) override;

private:
    enum class Way { None, Surface, Dmabuf, Upload, Image };

    void present();
    void setWay(Way way);

    PicturePointer m_picture;
    std::unique_ptr<PictureSurface> m_surface;
    // The item is taking the shape of a new picture.
    bool m_reshaping = false;
    // How the picture there is now is shown.
    Way m_way = Way::None;
    // The GPU didn't take a picture as the decoder left it, or OpenGL one
    // from memory: it won't take the next either.
    bool m_dmabufs = true;
    bool m_uploads = true;
};

