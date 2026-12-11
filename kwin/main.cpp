// SPDX-License-Identifier: MIT
// Plugin factory. Lives in its own TU so `metadata.json` is embedded once.

#include "flashfiltereffect.h"

namespace KWin
{

KWIN_EFFECT_FACTORY_SUPPORTED(FlashFilterEffect, "metadata.json", return FlashFilterEffect::supported();)

} // namespace KWin

#include "main.moc"
