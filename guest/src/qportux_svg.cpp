/*
 * portux: an SVG image format plugin for Sailfish OS programs. The SDK target has QtSvg but
 * not Qt's svg image format plugin (a package of its own on the phone), and Silica apps load
 * their icons and pictures as SVG through QImageReader (QML Image). This one renders the file
 * with QSvgRenderer at its own size or at the size the reader asks for.
 *
 * Built by .ci/build-sailfish-qpa.sh; the metadata moc would write comes from qportux_svg_meta.h
 * (.ci/qpa_meta.py), as for the platform plugin (qportux.cpp).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <QtCore/QPointer>
#include <QtCore/QVariant>
#include <QtGui/QImage>
#include <QtGui/QImageIOHandler>
#include <QtGui/QImageIOPlugin>
#include <QtGui/QPainter>
#include <QtSvg/QSvgRenderer>

namespace {

bool looks_like_svg(QIODevice *d)
{
    if (!d)
        return false;
    const QByteArray head = d->peek(1024);
    return head.startsWith("\x1f\x8b") || head.contains("<svg") || head.contains("<!DOCTYPE svg");
}

class SvgHandler : public QImageIOHandler
{
public:
    bool canRead() const override
    {
        if (!looks_like_svg(device()))
            return false;
        setFormat("svg");
        return true;
    }

    bool read(QImage *image) override
    {
        if (!load())
            return false;
        QSize size = m_scaled.isValid() ? m_scaled : m_renderer.defaultSize();
        if (m_clip.isValid())
            size = m_clip.size();
        if (size.isEmpty())
            return false;
        QImage out(size, QImage::Format_ARGB32_Premultiplied);
        out.fill(Qt::transparent);
        QPainter p(&out);
        if (m_clip.isValid()) {
            const QSize full = m_scaled.isValid() ? m_scaled : m_renderer.defaultSize();
            p.translate(-m_clip.topLeft());
            m_renderer.render(&p, QRectF(QPointF(0, 0), QSizeF(full)));
        } else {
            m_renderer.render(&p, QRectF(QPointF(0, 0), QSizeF(size)));
        }
        p.end();
        *image = out;
        return true;
    }

    QVariant option(ImageOption o) const override
    {
        switch (o) {
        case Size:
            return const_cast<SvgHandler *>(this)->load() ? m_renderer.defaultSize() : QSize();
        case ScaledSize:
            return m_scaled;
        case ClipRect:
            return m_clip;
        case ImageFormat:
            return QImage::Format_ARGB32_Premultiplied;
        default:
            return QVariant();
        }
    }

    void setOption(ImageOption o, const QVariant &v) override
    {
        if (o == ScaledSize)
            m_scaled = v.toSize();
        else if (o == ClipRect)
            m_clip = v.toRect();
    }

    bool supportsOption(ImageOption o) const override
    {
        return o == Size || o == ScaledSize || o == ClipRect || o == ImageFormat;
    }

private:
    bool load()
    {
        if (!m_tried) {
            m_tried = true;
            m_loaded = device() && m_renderer.load(device()->readAll());
        }
        return m_loaded;
    }

    QSvgRenderer m_renderer;
    QSize m_scaled;
    QRect m_clip;
    bool m_tried = false, m_loaded = false;
};

class SvgPlugin : public QImageIOPlugin
{
public:
    Capabilities capabilities(QIODevice *device, const QByteArray &format) const override
    {
        if (format == "svg" || format == "svgz")
            return CanRead;
        if (!format.isEmpty())
            return 0;
        return looks_like_svg(device) ? CanRead : Capabilities(0);
    }

    QImageIOHandler *create(QIODevice *device, const QByteArray &format) const override
    {
        SvgHandler *h = new SvgHandler;
        h->setDevice(device);
        h->setFormat(format.isEmpty() ? QByteArray("svg") : format);
        return h;
    }
};

} // namespace

#include "qportux_svg_meta.h"

extern "C" Q_DECL_EXPORT const char *qt_plugin_query_metadata()
{
    return reinterpret_cast<const char *>(qt_pluginMetaData);
}

extern "C" Q_DECL_EXPORT QObject *qt_plugin_instance()
{
    static QPointer<QObject> instance;
    if (!instance)
        instance = new SvgPlugin;
    return instance;
}
