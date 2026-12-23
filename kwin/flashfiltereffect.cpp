// SPDX-License-Identifier: MIT
// FlashFilter KWin effect. See flashfiltereffect.h.

#include "flashfiltereffect.h"

#include <core/output.h>
#include <core/region.h>
#include <core/rendertarget.h>
#include <effect/effecthandler.h>
#include <opengl/eglcontext.h>
#include <opengl/egldisplay.h>
#include <opengl/glframebuffer.h>
#include <scene/scene.h>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QSocketNotifier>

namespace KWin
{

namespace
{
// How often we retry connecting while flashfilter is not running. The core
// rate-limits too; this just drives it while nothing repaints.
constexpr auto kReconnectInterval = std::chrono::seconds(1);
}

FlashFilterEffect::FlashFilterEffect()
    : m_client("kwin")
{
    if (effects->makeOpenGLContextCurrent()) {
        if (EglContext *ctx = effects->openglContext()) {
            m_client.setEglDisplay(ctx->displayObject()->handle());
        }
    }

    m_client.onActiveChanged = [](bool) {
        // Entering: the next frames must be full repaints (see prePaintScreen).
        // Leaving: repaint once so the unfiltered desktop replaces the last
        // filtered frame, and isActive() going false re-allows direct scanout.
        effects->addRepaintFull();
    };
    m_client.onNotice = [this](ff::Notice notice) {
        // May fire mid-frame: send it from the event loop instead.
        QTimer::singleShot(0, this, [this, notice]() {
            notify(notice);
        });
    };

    connect(effects, &EffectsHandler::screenRemoved, this, [this](auto *screen) {
        if (effects->makeOpenGLContextCurrent()) {
            m_client.removeOutput(screen->name().toStdString());
        }
    });
    connect(&m_reconnectTimer, &QTimer::timeout, this, &FlashFilterEffect::tick);
    m_reconnectTimer.start(kReconnectInterval);
    tick();
}

FlashFilterEffect::~FlashFilterEffect()
{
    m_notifier.reset();
    if (effects->makeOpenGLContextCurrent()) {
        m_client.releaseGpuResources();
    }
}

bool FlashFilterEffect::supported()
{
    return effects->isOpenGLCompositing();
}

// A desktop notification (org.freedesktop.Notifications), so the user knows
// their screen stopped being filtered, and when it is again.
void FlashFilterEffect::notify(ff::Notice notice)
{
    const bool stopped = notice == ff::Notice::Stopped;
    const QString summary = stopped ? QStringLiteral("FlashFilter stopped filtering your screen")
                                    : QStringLiteral("FlashFilter is filtering your screen again");
    const QString body = stopped
        ? QStringLiteral("FlashFilter quit unexpectedly or stopped responding. Your screen is shown unfiltered until it is back.")
        : QString();
    QVariantMap hints;
    hints.insert(QStringLiteral("urgency"), QVariant::fromValue<uchar>(stopped ? 2 : 1));
    hints.insert(QStringLiteral("desktop-entry"), QStringLiteral("ffctl"));

    QDBusMessage msg = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.Notifications"),
                                                      QStringLiteral("/org/freedesktop/Notifications"),
                                                      QStringLiteral("org.freedesktop.Notifications"),
                                                      QStringLiteral("Notify"));
    // A critical notification stays up until dismissed or replaced; the
    // "filtering again" one replaces it and goes away on its own.
    msg << QStringLiteral("FlashFilter") << m_notificationId << QStringLiteral("ffctl") << summary << body
        << QStringList() << hints << int(stopped ? 0 : 5000);
    auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        const QDBusPendingReply<uint> reply = *w;
        if (reply.isValid()) {
            m_notificationId = reply.value();
        }
        w->deleteLater();
    });
}

void FlashFilterEffect::tick()
{
    m_client.tryConnect();
    syncNotifier();
}

// Keep a QSocketNotifier on whichever socket the core currently has, so CONFIG
// and STATE messages (the filter being toggled) are handled while idle.
void FlashFilterEffect::syncNotifier()
{
    if (m_client.fd() == m_notifierFd) {
        return;
    }
    m_notifier.reset();
    m_notifierFd = m_client.fd();
    if (m_notifierFd < 0) {
        return;
    }
    m_notifier = std::make_unique<QSocketNotifier>(m_notifierFd, QSocketNotifier::Read);
    connect(m_notifier.get(), &QSocketNotifier::activated, this, [this]() {
        m_client.dispatch();
        syncNotifier();
    });
}

bool FlashFilterEffect::isActive() const
{
    return m_client.active();
}

int FlashFilterEffect::requestedEffectChainPosition() const
{
    // Lowest position = outermost: our paintScreen wraps every other effect's,
    // so the frame we filter is the final one (zoom, colour filters, ... applied).
    return 0;
}

void FlashFilterEffect::prePaintScreen(ScreenPrePaintData &data)
{
    // Only the output's own primary view (a plain SceneView) is filtered.
    // Screencast views are FilteredSceneView subclasses; matching the exact
    // class keeps them out, and paintScreen copies the filtered frame into them.
    m_filterThisView = data.view && qstrcmp(data.view->metaObject()->className(), "KWin::SceneView") == 0;
    m_captureThisView = !m_filterThisView;
    if (m_filterThisView) {
        // Repaint everything, every frame: the filter's output can change
        // anywhere on screen, and the swapchain buffer we would otherwise
        // partially repaint holds the *filtered* previous frame, not the
        // composited one the filter needs as input.
        data.mask |= PAINT_SCREEN_TRANSFORMED;
        data.paint = Region::infinite();
        m_presentationTime = data.view->nextPresentationTimestamp();
    }
    effects->prePaintScreen(data);
}

bool FlashFilterEffect::paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask,
                                    const Region &deviceRegion, LogicalOutput *screen)
{
    if (!effects->paintScreen(renderTarget, viewport, mask, deviceRegion, screen)) {
        return false;
    }
    GLFramebuffer *fbo = renderTarget.framebuffer();
    if (!screen || !fbo || !m_client.active()) {
        return true;
    }
    if (!m_filterThisView) {
        // A screencast or screenshot of the output: show what the monitor shows.
        if (m_captureThisView) {
            ff::OutputInfo info;
            info.name = screen->name().toStdString();
            info.width = fbo->size().width();
            info.height = fbo->size().height();
            m_client.copyFilteredTo(info, fbo->handle());
        }
        return true;
    }

    ff::OutputInfo info;
    info.name = screen->name().toStdString();
    info.width = fbo->size().width();
    info.height = fbo->size().height();
    info.refreshMhz = screen->refreshRate();
    const uint64_t presentNs = m_presentationTime.count() > 0 ? uint64_t(m_presentationTime.count()) : ff::monotonicNs();

    bool repaint = false;
    m_client.processFrame(info, fbo->handle(), presentNs, &repaint);
    m_wantsRepaint |= repaint;
    // The socket may have been dropped (filter quit/hung) during the frame.
    syncNotifier();
    return true;
}

void FlashFilterEffect::postPaintScreen()
{
    if (m_wantsRepaint) {
        m_wantsRepaint = false;
        effects->addRepaintFull();
    }
    effects->postPaintScreen();
}

} // namespace KWin
