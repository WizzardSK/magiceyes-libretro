/* Qt 5.6 platform plugin for Sailfish OS programs ("portux", QT_QPA_PLATFORM=portux).
 *
 * Sailfish draws through its Wayland compositor (lipstick), which does not run here. This plugin
 * takes the place of Qt's wayland-egl plugin the way eglfs does on a device without a window
 * system: one screen, every window full screen on it, OpenGL ES through EGL. The EGL is
 * glpass (guest/src/glpass.c), which renders on the host GPU; its window surface takes its size
 * from the shared frame buffer's width and height, set here before the surface is made. The
 * touchscreen comes from the same shared memory (touch_x/touch_y/touch_down, in screen pixels),
 * as the X11 stand-in reads it for MeeGo.
 *
 * No moc: the plugin class has no signals or slots, qobject_cast to QPlatformIntegrationPlugin
 * finds the Qt class's meta-object, and the plugin's metadata (the binary JSON Qt 5.6's moc
 * writes, in the .qtmetadata section) comes from qportux_meta.h, made by .ci/qpa_meta.py.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QTimerEvent>
#include <QtGui/QGuiApplication>
#include <QtGui/QOffscreenSurface>
#include <QtGui/QOpenGLContext>
#include <QtGui/QSurfaceFormat>
#include <QtGui/QTouchDevice>
#include <QtGui/QWindow>
#include <qpa/qplatformintegration.h>
#include <qpa/qplatformintegrationplugin.h>
#include <qpa/qplatformnativeinterface.h>
#include <qpa/qplatformopenglcontext.h>
#include <qpa/qplatformoffscreensurface.h>
#include <qpa/qplatformscreen.h>
#include <qpa/qplatformwindow.h>
#include <qpa/qplatformbackingstore.h>
#include <qpa/qwindowsysteminterface.h>
#include <QtPlatformSupport/private/qeglconvenience_p.h>
#include <QtPlatformSupport/private/qeglpbuffer_p.h>
#include <QtPlatformSupport/private/qeglplatformcontext_p.h>
#include <QtPlatformSupport/private/qgenericunixeventdispatcher_p.h>
#include <QtPlatformSupport/private/qgenericunixfontdatabase_p.h>
#include <QtGui/QImage>

#include <EGL/egl.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include "gp2xshm.h"

/* A Jolla phone's 540x960 scaled to the shared frame buffer's 768 rows */
static int scr_w = 432, scr_h = 768;

static bool qlog()
{
    static int v = -1;
    if (v < 0)
        v = getenv("PORTUX_QPA_LOG") != nullptr;
    return v;
}

static gp2x_shm_t *g_shm;

static void shm_attach()
{
    if (g_shm)
        return;
    char path[64];
    snprintf(path, sizeof path, "/dev/shm%s", GP2XSHM_NAME);
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return;
    void *p = mmap(nullptr, sizeof(gp2x_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p != MAP_FAILED)
        g_shm = static_cast<gp2x_shm_t *>(p);
}

class PortuxScreen : public QPlatformScreen
{
public:
    QRect geometry() const override { return QRect(0, 0, scr_w, scr_h); }
    int depth() const override { return 32; }
    QImage::Format format() const override { return QImage::Format_RGB32; }
    /* a 4.5" phone's panel at this size: Silica sizes things in pixels, the fonts in points */
    QSizeF physicalSize() const override { return QSizeF(scr_w * 0.1, scr_h * 0.1); }
    Qt::ScreenOrientation nativeOrientation() const override { return Qt::PortraitOrientation; }
    Qt::ScreenOrientation orientation() const override { return Qt::PortraitOrientation; }
    qreal refreshRate() const override { return 60; }
    QString name() const override { return QStringLiteral("portux"); }
};

class PortuxWindow : public QPlatformWindow
{
public:
    explicit PortuxWindow(QWindow *w) : QPlatformWindow(w), m_id(++s_ids) {}
    ~PortuxWindow() override
    {
        if (m_surface != EGL_NO_SURFACE)
            eglDestroySurface(m_display, m_surface);
    }

    /* every window covers the screen, as on the phone */
    void setGeometry(const QRect &) override
    {
        const QRect full(0, 0, scr_w, scr_h);
        QPlatformWindow::setGeometry(full);
        QWindowSystemInterface::handleGeometryChange(window(), full);
    }
    QRect geometry() const override { return QRect(0, 0, scr_w, scr_h); }
    void setVisible(bool visible) override
    {
        if (qlog())
            fprintf(stderr, "portux-qpa: window %d %s\n", (int)m_id, visible ? "shown" : "hidden");
        if (visible) {
            setGeometry(QRect());
            s_top = window();
            QWindowSystemInterface::handleWindowActivated(window());
        }
        QWindowSystemInterface::handleExposeEvent(window(), visible ? QRegion(0, 0, scr_w, scr_h) : QRegion());
        QWindowSystemInterface::flushWindowSystemEvents();
    }
    void requestActivateWindow() override { QWindowSystemInterface::handleWindowActivated(window()); }
    WId winId() const override { return m_id; }

    EGLSurface surface(EGLDisplay d, EGLConfig c)
    {
        if (m_surface == EGL_NO_SURFACE) {
            shm_attach();
            if (g_shm) {
                /* glpass's window surface is the size of the shared frame buffer */
                g_shm->width = scr_w;
                g_shm->height = scr_h;
            }
            m_display = d;
            m_surface = eglCreateWindowSurface(d, c, (EGLNativeWindowType)0, nullptr);
            if (qlog())
                fprintf(stderr, "portux-qpa: window %d surface %p\n", (int)m_id, m_surface);
        }
        return m_surface;
    }

    static QPointer<QWindow> s_top;

private:
    static WId s_ids;
    WId m_id;
    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLSurface m_surface = EGL_NO_SURFACE;
};
QPointer<QWindow> PortuxWindow::s_top;
WId PortuxWindow::s_ids = 0;

class PortuxContext : public QEGLPlatformContext
{
public:
    PortuxContext(const QSurfaceFormat &f, QPlatformOpenGLContext *share, EGLDisplay d, EGLConfig *c)
        : QEGLPlatformContext(f, share, d, c) {}

protected:
    EGLSurface eglSurfaceForPlatformSurface(QPlatformSurface *s) override
    {
        if (s->surface()->surfaceClass() == QSurface::Window)
            return static_cast<PortuxWindow *>(s)->surface(eglDisplay(), eglConfig());
        return static_cast<QEGLPbuffer *>(s)->pbuffer();
    }
};

/* Widgets' raster windows: drawn into an image nobody shows (Sailfish programs are QML) */
class PortuxBackingStore : public QPlatformBackingStore
{
public:
    explicit PortuxBackingStore(QWindow *w) : QPlatformBackingStore(w) {}
    QPaintDevice *paintDevice() override { return &m_image; }
    void flush(QWindow *, const QRegion &, const QPoint &) override {}
    void resize(const QSize &size, const QRegion &) override
    {
        if (m_image.size() != size)
            m_image = QImage(size, QImage::Format_RGB32);
    }

private:
    QImage m_image;
};

class PortuxNative : public QPlatformNativeInterface
{
public:
    EGLDisplay display = EGL_NO_DISPLAY;
    void *nativeResourceForIntegration(const QByteArray &r) override
    {
        if (r == "egldisplay")
            return display;
        return nullptr;
    }
};

/* The touchscreen from the shared memory, polled on the GUI thread */
class PortuxInput : public QObject
{
public:
    PortuxInput()
    {
        m_dev = new QTouchDevice;
        m_dev->setName(QStringLiteral("portux touchscreen"));
        m_dev->setType(QTouchDevice::TouchScreen);
        m_dev->setCapabilities(QTouchDevice::Position | QTouchDevice::Area | QTouchDevice::NormalizedPosition);
        QWindowSystemInterface::registerTouchDevice(m_dev);
        startTimer(8);
    }

protected:
    void timerEvent(QTimerEvent *) override
    {
        shm_attach();
        QWindow *w = PortuxWindow::s_top;
        if (!g_shm || !w)
            return;
        const bool down = g_shm->touch_down != 0;
        const int x = g_shm->touch_x, y = g_shm->touch_y;
        if (!down && !m_down)
            return;
        if (down && m_down && x == m_x && y == m_y)
            return;
        QWindowSystemInterface::TouchPoint tp;
        tp.id = 0;
        tp.state = !m_down ? Qt::TouchPointPressed : !down ? Qt::TouchPointReleased : Qt::TouchPointMoved;
        const QPointF pos(down ? x : m_x, down ? y : m_y);
        tp.area = QRectF(pos.x() - 4, pos.y() - 4, 8, 8);
        tp.normalPosition = QPointF(pos.x() / scr_w, pos.y() / scr_h);
        tp.pressure = down ? 1 : 0;
        QList<QWindowSystemInterface::TouchPoint> pts;
        pts.append(tp);
        if (qlog())
            fprintf(stderr, "portux-qpa: touch %d at %d,%d\n", (int)tp.state, (int)pos.x(), (int)pos.y());
        QWindowSystemInterface::handleTouchEvent(w, m_dev, pts);
        m_down = down;
        m_x = x;
        m_y = y;
    }

private:
    QTouchDevice *m_dev;
    bool m_down = false;
    int m_x = 0, m_y = 0;
};

class PortuxIntegration : public QPlatformIntegration
{
public:
    PortuxIntegration()
    {
        const char *sz = getenv("PORTUX_QPA_SIZE");
        int w, h;
        if (sz && sscanf(sz, "%dx%d", &w, &h) == 2 && w > 0 && h > 0 && w <= GP2XSHM_MAXW && h <= GP2XSHM_MAXH) {
            scr_w = w;
            scr_h = h;
        }
        m_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        EGLint major = 0, minor = 0;
        if (!eglInitialize(m_display, &major, &minor))
            fprintf(stderr, "portux-qpa: eglInitialize failed\n");
        m_native.display = m_display;
        m_screen = new PortuxScreen;
        screenAdded(m_screen, true);
        if (qlog())
            fprintf(stderr, "portux-qpa: %dx%d, EGL %d.%d\n", scr_w, scr_h, major, minor);
    }
    ~PortuxIntegration() override
    {
        delete m_input;
        destroyScreen(m_screen);
        eglTerminate(m_display);
    }

    void initialize() override { m_input = new PortuxInput; }

    bool hasCapability(Capability cap) const override
    {
        switch (cap) {
        case ThreadedPixmaps:
        case OpenGL:
        case WindowManagement:
        case RasterGLSurface:
            return true;
        default:
            return false;
        }
    }

    QPlatformWindow *createPlatformWindow(QWindow *w) const override
    {
        PortuxWindow *pw = new PortuxWindow(w);
        pw->setGeometry(QRect());
        return pw;
    }
    QPlatformBackingStore *createPlatformBackingStore(QWindow *w) const override { return new PortuxBackingStore(w); }
    QPlatformOpenGLContext *createPlatformOpenGLContext(QOpenGLContext *c) const override
    {
        QSurfaceFormat f = c->format();
        f.setRenderableType(QSurfaceFormat::OpenGLES);
        EGLConfig cfg = q_configFromGLFormat(m_display, f);
        QPlatformOpenGLContext *share = c->shareHandle();
        return new PortuxContext(f, share, m_display, &cfg);
    }
    QPlatformOffscreenSurface *createPlatformOffscreenSurface(QOffscreenSurface *s) const override
    {
        return new QEGLPbuffer(m_display, s->requestedFormat(), s);
    }
    QAbstractEventDispatcher *createEventDispatcher() const override { return createUnixEventDispatcher(); }
    QPlatformFontDatabase *fontDatabase() const override { return &m_fonts; }
    QPlatformNativeInterface *nativeInterface() const override { return const_cast<PortuxNative *>(&m_native); }

private:
    EGLDisplay m_display = EGL_NO_DISPLAY;
    PortuxScreen *m_screen = nullptr;
    PortuxInput *m_input = nullptr;
    mutable QGenericUnixFontDatabase m_fonts;
    PortuxNative m_native;
};

class PortuxPlugin : public QPlatformIntegrationPlugin
{
public:
    QPlatformIntegration *create(const QString &key, const QStringList &) override
    {
        if (key.compare(QLatin1String("portux"), Qt::CaseInsensitive) == 0)
            return new PortuxIntegration;
        return nullptr;
    }
};

/* what Q_PLUGIN_METADATA and moc would give: the metadata, and the one instance */
#include "qportux_meta.h"

extern "C" Q_DECL_EXPORT const char *qt_plugin_query_metadata()
{
    return reinterpret_cast<const char *>(qt_pluginMetaData);
}

extern "C" Q_DECL_EXPORT QObject *qt_plugin_instance()
{
    static QPointer<QObject> instance;
    if (!instance)
        instance = new PortuxPlugin;
    return instance;
}
