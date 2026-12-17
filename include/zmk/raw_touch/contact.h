/*
 * Copyright (c) 2026 Mrinal Kalakrishnan
 *
 * SPDX-License-Identifier: MIT
 *
 * Scans: how a driver for a pad that tracks several fingers hands them to
 * the module.
 *
 * A scan is the complete set of fingers on the pad at one sample time, and
 * a finger is a contact with an id that stays the same for as long as it
 * stays down. Scans are state, not events: a contact missing from a scan
 * has lifted, and a scan with no contacts means every finger is up.
 *
 * A scan is reported on the pad's input device as one vendor-typed input
 * event per finger, preceded by a begin event:
 *
 *   type = ZMK_RAW_TOUCH_CONTACT_TYPE
 *   first:  code  = ZMK_RAW_TOUCH_SCAN_BEGIN, value = number of contacts
 *   then, per contact:
 *           code  = id << 8 | strength
 *           value = x | y << 16
 *   sync on the scan's last event (the begin event itself when no finger
 *   is down)
 *
 * Packed rather than one event per field, because on a split keyboard each
 * input event is one notification on the split link: this is at most six
 * events per scan, two for a single finger. The begin event matters for
 * more than the count. A listener's scroll marker latches when an event
 * from the device passes through its chain, and the module reads the latch
 * on the scan's last event; with at least two events per scan the latch is
 * set before it is read whichever order the two input callbacks run in
 * (zmk/raw_touch/scroll.h).
 *
 * Drivers call zmk_raw_touch_report_scan() rather than packing events
 * themselves. The header is self-contained (Zephyr headers only) so that a
 * driver outside ZMK's `app` target can include it; the module adds its
 * include directory to every target.
 *
 * Single-contact drivers need none of this: INPUT_ABS_X, INPUT_ABS_Y and
 * INPUT_ABS_Z per sample, with a release of all zeros, remain the other
 * accepted input.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>

/** Event type of scan events: the second vendor-specific type Zephyr
 * reserves. The first carries the split relay's stamp and version
 * (zmk/raw_touch/split_stamp.h). */
#define ZMK_RAW_TOUCH_CONTACT_TYPE (INPUT_EV_VENDOR_START + 1)

/** Code of the event that opens a scan ('S' 'C'); its value is the number
 * of contact events that follow. Contact codes are at most 0x07FF (id below
 * 8), so they cannot be mistaken for it. */
#define ZMK_RAW_TOUCH_SCAN_BEGIN 0x5343

/** Contact ids run from 0 to this. The module streams contact i in report
 * slot i and ignores ids at or above the pad's `max-contacts`. */
#define ZMK_RAW_TOUCH_CONTACT_ID_MAX 7

/** Coordinates run from 0 to this, as for single-contact pads. */
#define ZMK_RAW_TOUCH_COORD_MAX 0x7FFF

struct zmk_raw_touch_scan_contact {
    /** Stable for as long as the finger stays down; 0 to 7. */
    uint8_t id;
    /** Touch strength, 0 to 255; how a driver maps its sensor's scale to
     * this range is its own decision. */
    uint8_t strength;
    /** Raw, untransformed pad counts, 0 to ZMK_RAW_TOUCH_COORD_MAX. */
    uint16_t x;
    uint16_t y;
};

/**
 * @brief Report one scan on a pad's input device.
 *
 * @param dev The pad's input device (the one its zmk,raw-touch-pad node
 *        names).
 * @param contacts The contacts down now, in any order; NULL when @p count
 *        is 0.
 * @param count Number of contacts, 0 when every finger is up.
 * @param timeout Passed to input_report(). A driver reporting from its own
 *        work item can wait (K_FOREVER), as for any other input event; on
 *        the input thread itself only K_NO_WAIT is safe.
 *
 * @return 0, or the first input_report() error, after which the rest of
 *         the scan is not reported. The module discards a scan it did not
 *         receive whole when the next one begins.
 */
static inline int zmk_raw_touch_report_scan(const struct device *dev,
                                            const struct zmk_raw_touch_scan_contact *contacts,
                                            size_t count, k_timeout_t timeout) {
    int ret = input_report(dev, ZMK_RAW_TOUCH_CONTACT_TYPE, ZMK_RAW_TOUCH_SCAN_BEGIN,
                           (int32_t)count, count == 0, timeout);

    for (size_t i = 0; ret == 0 && i < count; i++) {
        const struct zmk_raw_touch_scan_contact *c = &contacts[i];
        uint16_t code = (uint16_t)(((c->id & ZMK_RAW_TOUCH_CONTACT_ID_MAX) << 8) | c->strength);
        int32_t value = (int32_t)((uint32_t)(c->x & ZMK_RAW_TOUCH_COORD_MAX) |
                                  ((uint32_t)(c->y & ZMK_RAW_TOUCH_COORD_MAX) << 16));

        ret = input_report(dev, ZMK_RAW_TOUCH_CONTACT_TYPE, code, value, i + 1 == count, timeout);
    }

    return ret;
}
