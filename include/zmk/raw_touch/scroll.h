/*
 * Copyright (c) 2026 Mrinal Kalakrishnan
 *
 * SPDX-License-Identifier: MIT
 *
 * Scroll-context detection.
 *
 * ZMK core's input listener is not extensible from a module, so scroll
 * context is detected by the marker input processor itself: when the
 * marker is reached by an event from a pad's input device, it latches a
 * flag in that pad's data. The pad's frame handler reads and clears the
 * flag on each of its own events and folds it into the frame.
 *
 * This is reliable from the first frame of a touch because a frame is at
 * least two input events - ABS_X, ABS_Y and ABS_Z from a single-contact
 * driver, or a scan's begin event and one event per finger from a contact
 * driver (zmk/raw_touch/contact.h) - and the listener's processor chain
 * runs on all of them, whereas the pad's frame handler acts only on the
 * last. So the marker has already been reached at least once this frame
 * whichever order the two input callbacks run in.
 *
 * The same holds for a zmk,raw-touch-fingers child device, whose chain the
 * module learns by sending each scan through it as a three-event virtual
 * finger and reading the child's latch when the last of them comes back.
 * An all-up scan from a contact driver is a single event and cannot be
 * read this way; it carries the context of the scan before it.
 *
 * It is also strictly more faithful than reimplementing the listener's
 * chain walk: the marker runs if and only if the chain containing it is
 * the one actually handling the event, so layer-overlay ordering and
 * process-next shadowing are honoured by construction.
 */

#pragma once

#include <zephyr/device.h>

#if IS_ENABLED(CONFIG_ZMK_RAW_TOUCH)

/** Latch that a marker processor was reached by an event from @p dev, for
 * every pad whose input device, or one of whose zmk,raw-touch-fingers
 * devices, @p dev is. Defined in src/raw_touch.c. */
void zmk_raw_touch_scroll_mark(const struct device *dev);

#else

/* No pads in this build: the marker has nothing to mark. */
static inline void zmk_raw_touch_scroll_mark(const struct device *dev) { ARG_UNUSED(dev); }

#endif
