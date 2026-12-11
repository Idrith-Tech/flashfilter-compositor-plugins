// SPDX-License-Identifier: MIT
// FlashFilter KWin effect.
//
// Sits outermost in the effect chain, so what it sees is the final composited
// frame (other effects included). For each output's primary render it lets the
// rest of the chain paint as usual, then hands the framebuffer to the shared
// hook core, which round-trips it through flashfilter and writes the filtered
// frame back before KWin presents it.
//
// While the filter is on, `isActive()` is true, which (via the default
// `blocksDirectScanout()`) also keeps KWin from scanning a fullscreen window out
// directly or moving windows onto overlay planes. Both would bypass the filter.

#pragma once

#include <effect/effect.h>

#include <QTimer>

#include <memory>

#include "ff_hook.hpp"

class QSocketNotifier;

namespace KWin
{

class FlashFilterEffect : public Effect
{
    Q_OBJECT

public:
    FlashFilterEffect();
    ~FlashFilterEffect() override;

    static bool supported();

    void prePaintScreen(ScreenPrePaintData &data) override;
    bool paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask,
                     const Region &deviceRegion, LogicalOutput *screen) override;
    void postPaintScreen() override;
    bool isActive() const override;
    int requestedEffectChainPosition() const override;

private:
    void tick();
    void syncNotifier();
    void notify(ff::Notice notice);

    ff::HookClient m_client;
    QTimer m_reconnectTimer;
    std::unique_ptr<QSocketNotifier> m_notifier;
    int m_notifierFd = -1;

    // Set in prePaintScreen for the view being painted. Only an output's own
    // primary view goes through the filter. Other views of an output
    // (screencasts, screenshots) get a copy of its latest filtered frame
    // instead, since filtering the same frames twice would confuse the filter.
    bool m_filterThisView = false;
    bool m_captureThisView = false;
    // The desktop notification we last showed, so the next one replaces it.
    uint m_notificationId = 0;
    std::chrono::nanoseconds m_presentationTime{0};
    bool m_wantsRepaint = false;
};

} // namespace KWin
