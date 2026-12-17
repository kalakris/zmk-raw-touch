/*
 * Copyright (c) 2026 Mrinal Kalakrishnan
 *
 * SPDX-License-Identifier: MIT
 *
 * Raw touch scans (protocol 5): forwards the fingers on a trackpad - one
 * scan per pad sample, every contact with its position and touch strength -
 * to the host over a vendor-defined HID report (see zmk/raw_touch/hid.h).
 *
 * Two kinds of driver feed it. A single-contact pad running in absolute
 * mode sends INPUT_ABS_X, INPUT_ABS_Y and INPUT_ABS_Z per sample, with a
 * release of all zeros; that is a scan of at most one contact. A pad that
 * tracks several fingers sends scans with zmk_raw_touch_report_scan()
 * (zmk/raw_touch/contact.h). Everything below works on scans.
 *
 * Reports are emitted only while the selected endpoint's host holds a
 * live lease (see raw_touch_lease.c) - i.e. only in RawTouch mode, never
 * in Standard mode: one report per scan while any finger is down (~100 Hz),
 * plus exactly one all-up report (contacts == 0) when the last finger
 * lifts. Without a lease, nothing is emitted - nobody is listening, and the
 * wasted BLE airtime is real. If the lease lapses mid-touch, one final
 * synthetic all-up report (flags bit 2 clear) closes the gesture of the
 * host that saw the touch before the stream goes quiet. Each report carries
 * a per-pad sequence number (drop detection) and a device-side timestamp in
 * 100 us units (host-side velocity that BLE batching cannot distort), and a
 * pad relayed from a split peripheral flags which split link delivered it.
 * A feature report on the same report ID describes the protocol version,
 * this build's module version, the SoC's device id, the pads present and,
 * per pad, its resolution, orientation, coordinate ranges, contact count
 * and the module version of the half that owns it.
 *
 * One instance per zmk,raw-touch-pad devicetree node. Nothing here is
 * specific to any particular touchpad ASIC: the node names the input
 * device and declares the geometry, orientation and tap parameters that
 * the pad's own driver binding would otherwise have to supply.
 *
 * Finger counts select chains. The pad's own input device is the chain of
 * one finger; each zmk,raw-touch-fingers child node is an input device of
 * its own for a larger count, and a count without a child uses the nearest
 * lower one. Motion and taps go to the chain of the fingers down now, so a
 * zmk,input-listener on a child decides what that many fingers do, the way
 * a layer overlay decides for one finger.
 *
 * Gesture context: scans carry the scroll-mode flag while their chain
 * contains the zmk,input-processor-raw-touch-scroll marker (see the
 * commentary in zmk/raw_touch/scroll.h). A child chain's context is only
 * known once an event from the child device has passed through its
 * listener, so a scan for a child is forwarded to it as a virtual finger -
 * the three ABS events a one-finger pad would send - and finished when
 * that group comes back to this module on the same input thread.
 *
 * Standard mode: the mean of the fingers' movement is injected as
 * REL_X/REL_Y on the chain's device, so its listener (pointer scaling,
 * wheel mapping, temp layers, buttons) keeps working without a host. A
 * live host lease suppresses only the gesture-context motion.
 *
 * Tap-to-click: when the pad node sets tap-click, a touch whose fingers all
 * lift within tap-max-ms and none of which strays more than
 * tap-max-movement raw counts (Chebyshev distance) from where it landed
 * injects an INPUT_BTN_0 press + release on the chain of the largest finger
 * count the touch reached. A touch in gesture context taps only with
 * tap-click-while-scrolling, and while a host holds the lease that tap is
 * parked until the host confirms it (zmk/raw_touch/tap.h): the host is the
 * only party that knows whether the touch merely caught a coasting
 * momentum tail.
 */

#define DT_DRV_COMPAT zmk_raw_touch_pad

#include <stdlib.h>
#include <string.h>

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/input/input.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

LOG_MODULE_DECLARE(zmk_raw_touch, CONFIG_ZMK_RAW_TOUCH_LOG_LEVEL);

#include <zmk/raw_touch/contact.h>
#include <zmk/raw_touch/lease.h>
#include <zmk/raw_touch/hid.h>
#include <zmk/raw_touch/scroll.h>
#include <zmk/raw_touch/split_stamp.h>
#include <zmk/raw_touch/tap.h>
#include <zmk/raw_touch/transport.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE) && IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)
#include <zmk/split/transport/central.h>

/* With both split transports built, which one carries the peripheral's
 * events is decided at run time, and ZMK exposes it through no API. These
 * are ZMK's own definitions: the transport src/split/central.c has
 * selected, and the Bluetooth transport's registration in
 * src/split/bluetooth/central.c. Should ZMK rename or hide either, the
 * build fails to link rather than misreporting. */
extern const struct zmk_split_transport_central *active_transport;
extern struct zmk_split_transport_central bt_central;
#endif
#endif

/* The input thread's queue is what makes re-injection work: the motion,
 * taps and virtual fingers reported from inside an input callback are
 * dispatched after the event being handled, not nested inside it, and a
 * tap confirmed from a transport's thread reaches the listener on the
 * input thread like any other event. */
BUILD_ASSERT(IS_ENABLED(CONFIG_INPUT_MODE_THREAD),
             "zmk,raw-touch-pad requires CONFIG_INPUT_MODE_THREAD");

/* Contacts per pad, and therefore chains per pad: the pad's own device for
 * one finger plus at most one child for each larger count. */
#define RT_CONTACTS_MAX ZMK_RAW_TOUCH_CONTACTS_MAX

/* A chain: the input device that one finger count's motion and taps are
 * sent on, and that count. Chain 0 is the pad's own device. */
struct raw_touch_chain {
    const struct device *dev;
    uint8_t fingers;
};

struct raw_touch_pad_config {
    /* The input device producing the pad's samples, and chains[0].dev. */
    const struct device *dev;

    uint8_t pad_id;
    uint8_t max_contacts;

    /* A pad driver's own invert/rotate feed transforms typically only
     * apply to its relative mode, so mirror them here when deriving
     * motion from the raw absolute coordinates. The streamed scans stay
     * untransformed; the same property values go out verbatim in the
     * feature report's orientation byte so hosts can apply them. */
    bool rotate_90;
    bool x_invert;
    bool y_invert;

    bool tap_click;
    bool tap_click_while_scrolling;
    uint16_t tap_max_ms;
    uint16_t tap_max_movement;

    uint16_t settle_ms;

    /* ZMK_RAW_TOUCH_PAD_IS_RELAYED(): the pad's half is the peripheral,
     * which announces its own module version for the pad's feature slot,
     * and the pad's reports carry the relay flags. */
    bool relayed;

    /* This pad's slot in the feature report (ZMK_RAW_TOUCH_FEATURE_SLOT()). */
    uint8_t feature_slot;

    const struct raw_touch_chain *chains;
    uint8_t num_chains;
};

struct raw_touch_point {
    uint16_t x, y;
    uint8_t strength;
};

/* The events of one sample on one chain's device: a scan or ABS frame on
 * the pad's own device, a virtual finger on a child. */
struct raw_touch_group {
    /* An event of this group has been seen. */
    bool open;
    /* Events seen in it, saturating. */
    uint8_t events;
    /* Scroll-context marks seen while it was open. */
    bool scroll;
};

/* A scan as it is finished: streamed, turned into motion, closing a tap. */
struct raw_touch_scan {
    /* The chain its finger count selects; for an all-up scan, the chain of
     * the scan before it. */
    uint8_t chain;
    uint8_t mask;
    struct raw_touch_point at[RT_CONTACTS_MAX];
    /* Motion for the chain, oriented; zero while the fingers settle. */
    int32_t dx, dy;
    uint16_t ts;
};

struct raw_touch_pad_data {
    /* The sample being assembled from the pad device's events. */
    struct {
        struct raw_touch_point at[RT_CONTACTS_MAX];
        uint8_t mask;
        /* Contact events still to come in the scan being received. */
        uint8_t remaining;
        /* A scan's begin event has been seen and its contacts are coming. */
        bool receiving;
    } in;

    /* Per chain: the group being received on its device, the latch the
     * scroll marker sets when the chain handles an event of that device
     * (zmk_raw_touch_scroll_mark()), and the context the chain showed last
     * - for a scan whose own group cannot tell (see raw_touch_deliver()). */
    struct raw_touch_group group[RT_CONTACTS_MAX];
    atomic_t marked[RT_CONTACTS_MAX];
    bool chain_ctx[RT_CONTACTS_MAX];

    /* Peripheral sample times, when the pad is relayed from a split
     * peripheral running the split-stamp processor (see
     * zmk/raw_touch/split_stamp.h). */
    struct {
        /* The stamp for the sample that closes next. Latest wins; taken by
         * every sample. */
        bool pending;
        uint16_t value;
        /* The last stamp minus the local clock when its sample was
         * processed (wrapping, in the timestamp's units). A sample whose
         * stamp was lost is dated local clock + this, which keeps it on
         * the pad's one timeline in the peripheral's clock domain. 0 for a
         * pad that has never been stamped, which leaves it on the local
         * clock. */
        uint16_t offset;
    } stamp;

    /* The touch in progress: from the first finger landing to the last one
     * lifting. */
    struct {
        bool active;
        /* Fingers in the last scan, the most the touch has had, and the
         * chain of the last scan. */
        uint8_t count;
        uint8_t peak;
        uint8_t chain;
        /* A finger lifted while others stayed down, at lift_ts: nothing
         * moves until settle-ms has passed. A latch rather than a deadline
         * compared on every scan, because sample times are 16-bit and
         * wrap: a deadline would read as pending again 3.3 s into a long
         * touch. */
        bool settling;
        uint16_t lift_ts;
        /* The last scan, for per-finger movement. */
        struct raw_touch_point prev[RT_CONTACTS_MAX];
        uint8_t prev_mask;
        /* The virtual finger forwarded to a child chain: where the phase
         * started, moved by each scan's motion, at the fingers' mean
         * strength. */
        uint16_t vx, vy;
        uint8_t vz;
        /* What the mean of the fingers' movement left over: the division's
         * remainder per axis, carried to the next scan of the same phase so
         * slow multi-finger motion adds up exactly. */
        int32_t rem_x, rem_y;
        /* Tap detection: when the touch began, where each contact landed,
         * whether the touch can still be a tap, and which chains were in
         * gesture context (bit c = chain c). */
        uint16_t down_ts;
        /* When the last scan arrived, on the uptime clock, and its sample
         * time (see raw_touch_end_stale_touch()). */
        uint32_t last_ms;
        uint16_t last_ts;
        struct raw_touch_point down[RT_CONTACTS_MAX];
        bool candidate;
        uint8_t marked_chains;
    } touch;

    /* A scan forwarded to a child chain and waiting for its group to come
     * back. */
    struct {
        bool active;
        struct raw_touch_scan scan;
    } pending;

    /* What the host has been sent. */
    struct {
        /* +1 per emitted report, wraps. */
        uint8_t seq;
        /* The last emitted report had contacts down, i.e. the host
         * currently believes fingers are down. Distinct from the touch
         * (the pad's physical state, which keeps tracking while no report
         * goes out): a mid-touch lease lapse must emit exactly one
         * synthetic all-up report so the host is not left holding phantom
         * fingers, and this is the state that says one is owed. */
        bool down;
        /* The endpoint index the last emitted report went to: the only
         * one a synthetic all-up report may go to. */
        int endpoint;
    } stream;

    struct {
        /* The parked tap: the k_uptime_get_32() deadline until which it
         * accepts a confirmation (0 = none) and the chain it goes to. Set
         * on the input thread and taken by zmk_raw_touch_tap_confirm() on
         * the transport's thread, always together under park_lock, so a
         * confirmation can never pair one tap's deadline with another's
         * chain. */
        struct k_spinlock park_lock;
        uint32_t parked_until;
        uint8_t parked_chain;
        /* 1 + the chain of an INPUT_BTN_0 release the input queue had no
         * room for; retried by the pad's next input callback. Set from
         * either thread. */
        atomic_t release_owed;
    } tap;

    /* Packed module version last announced by the owning half of a relayed
     * pad; 0 until it announces. Mirrors what the slot already holds, so
     * the LOG_INF fires once per change rather than once per touch. */
    uint8_t peer_version;
};

/* Taps are reported with K_NO_WAIT on every path. On the input thread,
 * waiting for room in the input queue would deadlock the queue being
 * dispatched from; a confirmed tap arrives on the BT RX thread or in the
 * USB stack's control-request context, which must not stall either.
 * Dropping a click beats both. */

/* Release INPUT_BTN_0, or owe the release when the input queue has no
 * room: the pad's next input callback retries it, so a press that went in
 * is never left held. */
static void raw_touch_release_tap(const struct raw_touch_pad_config *cfg,
                                  struct raw_touch_pad_data *data, uint8_t chain) {
    if (input_report_key(cfg->chains[chain].dev, INPUT_BTN_0, 0, true, K_NO_WAIT) != 0) {
        atomic_set(&data->tap.release_owed, chain + 1);
    }
}

/* Press and release are separate sync'd events, so the listener sends a
 * button-down report followed by a button-up report through the chain's
 * processors. A press that did not go in is a dropped click and owes no
 * release. */
static void raw_touch_emit_tap(const struct raw_touch_pad_config *cfg,
                               struct raw_touch_pad_data *data, uint8_t chain) {
    if (input_report_key(cfg->chains[chain].dev, INPUT_BTN_0, 1, true, K_NO_WAIT) == 0) {
        raw_touch_release_tap(cfg, data, chain);
    } else {
        LOG_DBG("Raw touch pad %d tap dropped: input queue full", cfg->pad_id);
    }
}

/* Every callback for the pad, whatever the event and whichever of its
 * devices, is a chance to send an owed tap release - the first is usually
 * the tap's own press coming back through the queue, which has freed a
 * slot. */
static void raw_touch_pay_owed_release(const struct raw_touch_pad_config *cfg,
                                       struct raw_touch_pad_data *data) {
    atomic_val_t owed = atomic_clear(&data->tap.release_owed);

    if (owed != 0) {
        raw_touch_release_tap(cfg, data, (uint8_t)(owed - 1));
    }
}

/* Device-side sample time (HID Scan Time convention, 100 us units): hosts
 * derive finger velocity from this rather than from arrival time, which
 * BLE connection-interval batching distorts. Read at most once per sample -
 * the 64-bit divide is not free on a Cortex-M.
 *
 * This is the local pad's clock, read when the sample is processed. A pad
 * relayed from a split peripheral is processed here too, after the split
 * hop, so for it this reading would carry the link's delivery jitter; the
 * peripheral can send its own reading along with the sample instead (see
 * zmk/raw_touch/split_stamp.h), and raw_touch_sample_timestamp() prefers
 * that. */
static uint16_t raw_touch_timestamp(void) { return (uint16_t)zmk_raw_touch_split_stamp_now(); }

/* Timestamp units per millisecond. */
#define RT_TIMESTAMP_PER_MS 10

/* Sample time from @p since to @p now, for comparing with a limit. The
 * timestamps are 16-bit and wrap every 6.5 s, so the difference is taken as
 * signed: a sample a little EARLIER than @p since - a relayed pad whose
 * stamp was lost and whose samples arrive bunched - reads as zero rather
 * than as ~6.5 s. That bounds the limits it is compared with to 3.2 s
 * (BUILD_ASSERTs on tap-max-ms and settle-ms); a touch reports every few
 * ms, so a limit is crossed long before the difference turns negative. */
static uint16_t raw_touch_elapsed(uint16_t now, uint16_t since) {
    int16_t d = (int16_t)(now - since);

    return d > 0 ? (uint16_t)d : 0;
}

/* Take the peripheral stamp for the sample being processed, if one arrived.
 * Every sample takes it, before anything can return early: left pending,
 * it would misdate a later sample. */
static bool raw_touch_take_stamp(struct raw_touch_pad_data *data, uint16_t *stamp) {
    bool have_stamp = data->stamp.pending;

    *stamp = data->stamp.value;
    data->stamp.pending = false;

    if (have_stamp) {
        data->stamp.offset = (uint16_t)(*stamp - raw_touch_timestamp());
    }

    return have_stamp;
}

/* The timestamp of the sample being processed, on the pad's one timeline:
 * its peripheral stamp when that arrived, and otherwise the local clock
 * shifted by the last stamp's offset. A pad that has never been stamped
 * has offset 0, i.e. the local clock. */
static uint16_t raw_touch_sample_timestamp(const struct raw_touch_pad_data *data, bool have_stamp,
                                           uint16_t stamp) {
    return have_stamp ? stamp : (uint16_t)(raw_touch_timestamp() + data->stamp.offset);
}

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
/* Whether the split link that delivered a relayed pad's samples to the
 * central is the Bluetooth transport rather than the wired one. Only
 * called for a relayed pad, i.e. on a central with a split transport.
 *
 * With a single split transport built it is the only one there is. With
 * both, it is the transport the central has selected: the central
 * discards peripheral events arriving on any other, so the samples of a
 * scan being processed came through the selected one. The scan handler
 * runs on the input thread just after the events are delivered, so only a
 * sample still in the input queue at the instant of a switch between
 * cable and wireless can be attributed to the transport selected after it. */
static bool raw_touch_relay_wireless(void) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE) && IS_ENABLED(CONFIG_ZMK_SPLIT_WIRED)
    return active_transport == &bt_central;
#else
    return IS_ENABLED(CONFIG_ZMK_SPLIT_BLE);
#endif
}
#endif

/* Flags bits 3-4: whether the pad's samples were relayed from a split
 * peripheral, and over which split link. Taken when the scan is finished,
 * so every report built from it - including a synthetic all-up one -
 * carries the link that delivered the pad's latest samples. */
static uint8_t raw_touch_relay_flags(const struct raw_touch_pad_config *cfg) {
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    if (cfg->relayed) {
        return ZMK_RAW_TOUCH_FLAGS_RELAYED |
               (raw_touch_relay_wireless() ? ZMK_RAW_TOUCH_FLAGS_RELAY_WIRELESS : 0);
    }
#else
    ARG_UNUSED(cfg);
#endif
    return 0;
}

/* The chain for @p fingers fingers: the child with the largest finger count
 * not above it, or the pad's own device. */
static uint8_t raw_touch_chain_for(const struct raw_touch_pad_config *cfg, uint8_t fingers) {
    uint8_t best = 0;

    for (uint8_t c = 1; c < cfg->num_chains; c++) {
        if (cfg->chains[c].fingers <= fingers &&
            cfg->chains[c].fingers > cfg->chains[best].fingers) {
            best = c;
        }
    }

    return best;
}

/* An event of the group on @p chain's device. The scroll latch is folded
 * into the group (see zmk/raw_touch/scroll.h for why the latch is already
 * correct by a group's second event, whichever order the input callbacks
 * run in).
 *
 * The latch is discarded rather than accumulated on the first event of a
 * group. A mark can be set *after* the previous group was handled (if the
 * listener's callback runs after ours, or from the motion and taps we
 * injected), and carrying that forward would flag the first sample of the
 * next touch with the context of the previous one. Since the discard
 * happens before the second event of the group is even dispatched, no mark
 * belonging to this group can be lost with it. */
static void raw_touch_group_event(struct raw_touch_pad_data *data, uint8_t chain) {
    struct raw_touch_group *g = &data->group[chain];
    bool marked = atomic_clear(&data->marked[chain]);

    if (g->open) {
        g->scroll = g->scroll || marked;
        g->events = (uint8_t)MIN(g->events + 1, UINT8_MAX);
    } else {
        g->open = true;
        g->scroll = false;
        g->events = 1;
    }
}

/* Close the group on @p chain. Returns whether it tells its chain's
 * context, which takes at least two events: the latch read on a lone event
 * is the one discarded as the previous group's. */
static bool raw_touch_group_close(struct raw_touch_pad_data *data, uint8_t chain, bool *context) {
    struct raw_touch_group *g = &data->group[chain];

    g->open = false;
    *context = g->scroll;

    return g->events >= 2;
}

enum raw_touch_tap_action {
    RT_TAP_NONE,
    RT_TAP_EMIT,
    /* Held for the host to confirm (see zmk/raw_touch/tap.h). */
    RT_TAP_PARK,
};

/* What the end of a touch does about a tap, decided once from the whole
 * touch and the lease as it stands at lift-off. The touch's context is
 * that of the chain the tap goes to: the chain of its largest finger
 * count. */
static enum raw_touch_tap_action raw_touch_tap_action(const struct raw_touch_pad_config *cfg,
                                                      const struct raw_touch_pad_data *data,
                                                      uint8_t tap_chain, bool lease_held) {
    if (!data->touch.candidate) {
        return RT_TAP_NONE;
    }

    if (!(data->touch.marked_chains & BIT(tap_chain))) {
        return RT_TAP_EMIT;
    }

    /* Gesture context vetoes the tap unless the pad opts out of the veto:
     * a flick on a scroll layer, or a touch that stops momentum in
     * RawTouch mode, must not click by default, but a dedicated scrolling
     * pad (or finger count) may want its taps, e.g. mapped to a right
     * click downstream. */
    if (!cfg->tap_click_while_scrolling) {
        return RT_TAP_NONE;
    }

    /* A leasing host runs the momentum, so only it knows whether the touch
     * merely caught a coasting tail: park the tap and let it decide.
     * Without the lease this is Standard mode, where taps are never
     * parked. */
    return lease_held ? RT_TAP_PARK : RT_TAP_EMIT;
}

/* Send one report for this pad to @p ep and record it as the last report
 * (what a host reading the input report sees).
 *
 * The send result is deliberately not checked. Both transports QUEUE the
 * report and protect all-up reports on the way out (src/raw_touch_txq.h),
 * so there is nothing a per-scan producer could usefully retry: the cases
 * that still lose a report (the bus or the link going away) are exactly the
 * cases where re-sending it would go nowhere either. */
static void raw_touch_send(const struct raw_touch_pad_config *cfg, struct raw_touch_pad_data *data,
                           struct zmk_raw_touch_endpoint ep, uint8_t mask,
                           const struct raw_touch_point *at, uint8_t flags, uint16_t ts) {
    struct zmk_raw_touch_report_body body = {
        .pad_id = cfg->pad_id,
        .flags = flags,
        .seq = data->stream.seq++,
        .timestamp = sys_cpu_to_le16(ts),
        .contacts = mask,
    };

    for (uint8_t i = 0; i < ZMK_RAW_TOUCH_REPORT_SLOTS; i++) {
        if (mask & BIT(i)) {
            body.slots[i].x = sys_cpu_to_le16(at[i].x);
            body.slots[i].y = sys_cpu_to_le16(at[i].y);
            body.slots[i].strength = at[i].strength;
        }
    }

    zmk_raw_touch_hid_set_last_report(&body);
    zmk_raw_touch_send_report(ep, &body);
}

/* Stream this scan to a leasing host, or close the host's gesture once the
 * lease is gone. */
static void raw_touch_stream_emit(const struct raw_touch_pad_config *cfg,
                                  struct raw_touch_pad_data *data, struct zmk_raw_touch_endpoint ep,
                                  bool lease_held, const struct raw_touch_scan *scan,
                                  bool context) {
    uint8_t relay_flags = raw_touch_relay_flags(cfg);
    uint8_t scroll_flag = context ? ZMK_RAW_TOUCH_FLAGS_SCROLL_MODE : 0;

    if (lease_held) {
        raw_touch_send(cfg, data, ep, scan->mask, scan->at,
                       scroll_flag | ZMK_RAW_TOUCH_FLAGS_LEASE_HELD | relay_flags, scan->ts);
        data->stream.down = scan->mask != 0;
        data->stream.endpoint = ep.index;
        return;
    }

    if (!data->stream.down) {
        /* No lease and nothing owed: emit nothing. */
        return;
    }

    /* The lease ended mid-touch (timeout, host release, endpoint switch -
     * see raw_touch_lease.c) and the last report the host saw had fingers
     * down. Emit exactly one synthetic all-up report so the host closes
     * its gesture instead of holding phantom fingers (runaway momentum),
     * then go silent. Bit 2 is clear - its meaning stays exact: "a host
     * lease was held when this scan was sampled" - which also tells the
     * host the firmware fallback is live again, so it must not add lift-off
     * momentum on top.
     *
     * Only to the endpoint that saw the touch: after an endpoint switch
     * the report would reach a host that never did, so nothing is sent and
     * the old host's silence watchdog closes the gesture. */
    if (ep.index == data->stream.endpoint) {
        raw_touch_send(cfg, data, ep, 0, scan->at, scroll_flag | relay_flags, scan->ts);
    }
    data->stream.down = false;
}

/* Everything that needs the scan's context: the stream, the Standard-mode
 * motion and, when the last finger has lifted, the tap. */
static void raw_touch_finish(const struct raw_touch_pad_config *cfg,
                             struct raw_touch_pad_data *data, const struct raw_touch_scan *scan,
                             bool context) {
    data->chain_ctx[scan->chain] = context;
    if (context) {
        data->touch.marked_chains |= BIT(scan->chain);
    }

    /* The endpoint this scan goes to, and whether its host holds a live
     * lease, read once and used for everything below: the report's flags,
     * its destination, the endpoint a synthetic all-up report is checked
     * against, and the motion suppression all describe the same endpoint.
     * Deliberately NOT latched across scans - emission, the flag and the
     * suppression must all revert on the very next scan after a lease
     * lapses or the endpoint switches away. */
    struct zmk_raw_touch_endpoint ep = zmk_raw_touch_selected_endpoint();
    bool lease_held = zmk_raw_touch_lease_held(ep.index);

    uint8_t tap_chain = raw_touch_chain_for(cfg, data->touch.peak);
    enum raw_touch_tap_action tap =
        scan->mask != 0 ? RT_TAP_NONE : raw_touch_tap_action(cfg, data, tap_chain, lease_held);

    if (tap == RT_TAP_PARK) {
        /* Before the all-up report goes out, so the tap is already parked
         * by the time the host can confirm it. */
        k_spinlock_key_t key = k_spin_lock(&data->tap.park_lock);

        data->tap.parked_until = k_uptime_get_32() + ZMK_RAW_TOUCH_TAP_CONFIRM_WINDOW_MS;
        data->tap.parked_chain = tap_chain;
        k_spin_unlock(&data->tap.park_lock, key);
    }

    raw_touch_stream_emit(cfg, data, ep, lease_held, scan, context);

    /* Everything from here on - motion and taps - runs whether or not a
     * host holds the lease, because it IS Standard mode (pointer, tap and
     * the chain's fallback).
     *
     * The lease suppresses exactly the gesture-context motion: while the
     * selected endpoint holds a lease it is not injected at all, so the
     * chain's wheel mapping has nothing to emit and the leasing host
     * (which turns the streamed scans into gestures) never sees doubled
     * scrolling. Pointer-context motion, taps and every key path are
     * untouched, and positions keep being tracked so the first motion
     * after the lease ends is an ordinary one-scan step, not a jump.
     * Hosts that never lease are unaffected. */
    if (scan->mask != 0 && !(lease_held && context) && (scan->dx != 0 || scan->dy != 0)) {
        const struct device *dev = cfg->chains[scan->chain].dev;

        /* K_NO_WAIT: dropping motion beats deadlocking the input queue we
         * are dispatched from. */
        input_report_rel(dev, INPUT_REL_X, scan->dx, false, K_NO_WAIT);
        input_report_rel(dev, INPUT_REL_Y, scan->dy, true, K_NO_WAIT);
    }

    if (tap == RT_TAP_EMIT) {
        raw_touch_emit_tap(cfg, data, tap_chain);
    }

    if (scan->mask == 0) {
        data->touch.active = false;
    }
}

/* Send the touch's virtual finger through a child chain as the group a
 * one-finger pad would send, so the module learns the chain's context when
 * the group comes back. Stops at the first event the input queue refuses,
 * so a group either arrives whole or ends without its Z event. */
static int raw_touch_forward(const struct raw_touch_pad_config *cfg,
                             const struct raw_touch_pad_data *data, uint8_t chain) {
    const struct device *dev = cfg->chains[chain].dev;
    int ret = input_report_abs(dev, INPUT_ABS_X, data->touch.vx, false, K_NO_WAIT);

    if (ret == 0) {
        ret = input_report_abs(dev, INPUT_ABS_Y, data->touch.vy, false, K_NO_WAIT);
    }
    if (ret == 0) {
        ret = input_report_abs(dev, INPUT_ABS_Z, data->touch.vz, true, K_NO_WAIT);
    }

    return ret;
}

/* Finish @p scan now if its context is known, or once its group has been
 * through a child chain.
 *
 * The group usually comes back before the next scan arrives: the driver
 * reports a scan at a time and the input thread drains the queue in
 * between. When the queue has a backlog, the next scan can arrive first,
 * and scans must still be finished in order. Hence one pending scan per
 * pad and three rules:
 *
 *  - The next scan for the same child replaces the pending one, adding its
 *    motion; the group already on its way finishes both. The stream loses
 *    nothing it needs - every scan restates every contact.
 *  - Any other scan, the all-up one included, first finishes the pending
 *    one with the context its chain showed last.
 *  - A group that comes back with nothing pending on its chain changes
 *    nothing (raw_touch_chain_event()).
 *
 * The last-shown context also stands in where a scan's own group cannot
 * tell: the all-up scan of a contact driver is a single event, and a
 * group the input queue refused never comes back. Before a child chain
 * has ever shown its context, that stand-in is "no context", so a scan
 * finished early then can emit its fallback motion once while a lease is
 * held. */
static void raw_touch_deliver(const struct raw_touch_pad_config *cfg,
                              struct raw_touch_pad_data *data, const struct raw_touch_scan *scan,
                              bool ctx_known, bool ctx) {
    if (data->pending.active) {
        if (scan->mask != 0 && scan->chain == data->pending.scan.chain) {
            int32_t dx = data->pending.scan.dx + scan->dx;
            int32_t dy = data->pending.scan.dy + scan->dy;

            data->pending.scan = *scan;
            data->pending.scan.dx = dx;
            data->pending.scan.dy = dy;
            return;
        }

        /* Known limitation: when this is the all-up scan, the pending
         * scan's own group has not come back, so a tap at the touch's end
         * is judged with the chain's last-shown context, and in RawTouch
         * mode may be emitted instead of parked. Only with a backed-up
         * input queue. */
        data->pending.active = false;
        raw_touch_finish(cfg, data, &data->pending.scan, data->chain_ctx[data->pending.scan.chain]);
    }

    if (scan->chain == 0 || scan->mask == 0) {
        raw_touch_finish(cfg, data, scan, ctx_known ? ctx : data->chain_ctx[scan->chain]);
        return;
    }

    if (raw_touch_forward(cfg, data, scan->chain) == 0) {
        data->pending.scan = *scan;
        data->pending.active = true;
    } else {
        LOG_DBG("Raw touch pad %d: input queue full, finishing a scan without its chain",
                cfg->pad_id);
        raw_touch_finish(cfg, data, scan, data->chain_ctx[scan->chain]);
    }
}

/* Mirror the pad's mounting onto raw motion, for the chains. */
static void raw_touch_orient(const struct raw_touch_pad_config *cfg, int32_t raw_dx, int32_t raw_dy,
                             int32_t *dx, int32_t *dy) {
    *dx = cfg->rotate_90 ? raw_dy : raw_dx;
    *dy = cfg->rotate_90 ? raw_dx : raw_dy;
    if (cfg->x_invert) {
        *dx = -*dx;
    }
    if (cfg->y_invert) {
        *dy = -*dy;
    }
}

/* A touch begins with its first finger. */
static void raw_touch_touch_begin(const struct raw_touch_pad_config *cfg,
                                  struct raw_touch_pad_data *data, uint16_t ts) {
    data->touch.active = true;
    data->touch.count = 0;
    data->touch.peak = 0;
    data->touch.chain = 0;
    data->touch.settling = false;
    data->touch.prev_mask = 0;
    data->touch.down_ts = ts;
    data->touch.candidate = cfg->tap_click;
    data->touch.marked_chains = 0;
    /* A new touch supersedes a parked tap the host never confirmed. */
    k_spinlock_key_t key = k_spin_lock(&data->tap.park_lock);

    data->tap.parked_until = 0;
    k_spin_unlock(&data->tap.park_lock, key);
}

/* Tap candidacy through this scan: the touch's duration, and how far each
 * contact has strayed from where it landed. Once a touch outlasts
 * tap-max-ms it stays out, whatever later timestamps read. */
static void raw_touch_tap_track(const struct raw_touch_pad_config *cfg,
                                struct raw_touch_pad_data *data, uint8_t mask, uint16_t ts) {
    if (raw_touch_elapsed(ts, data->touch.down_ts) > cfg->tap_max_ms * RT_TIMESTAMP_PER_MS) {
        data->touch.candidate = false;
    }

    for (uint8_t i = 0; i < RT_CONTACTS_MAX; i++) {
        if (!(mask & BIT(i))) {
            continue;
        }

        const struct raw_touch_point *p = &data->in.at[i];

        if (!(data->touch.prev_mask & BIT(i))) {
            data->touch.down[i] = *p;
            continue;
        }

        int travel_x = (int)p->x - (int)data->touch.down[i].x;
        int travel_y = (int)p->y - (int)data->touch.down[i].y;

        if (MAX(abs(travel_x), abs(travel_y)) > cfg->tap_max_movement) {
            data->touch.candidate = false;
        }
    }
}

/* A scan has arrived whole on the pad's own device: @p mask says which of
 * data->in.at are down. @p ctx_known / @p ctx are the context of the pad
 * device's own chain, as the scan's events found it.
 *
 * This is the part of design section 3.2 that depends only on the order of
 * scans; raw_touch_finish() does the rest once the chain's context is
 * known. */
static void raw_touch_scan_arrived(const struct raw_touch_pad_config *cfg,
                                   struct raw_touch_pad_data *data, uint8_t mask, bool ctx_known,
                                   bool ctx) {
    uint16_t stamp;
    bool have_stamp = raw_touch_take_stamp(data, &stamp);
    uint8_t n = (uint8_t)__builtin_popcount(mask);

    if (!data->touch.active && n == 0) {
        /* Nothing to stream while idle; also swallows any extra all-up
         * samples so exactly one all-up report goes out. */
        return;
    }

    /* The sample time. It also times taps and the settle time, so that for
     * a relayed pad the split link's delivery bunching cannot stretch or
     * shorten either. */
    uint16_t ts = raw_touch_sample_timestamp(data, have_stamp, stamp);

    if (!data->touch.active) {
        raw_touch_touch_begin(cfg, data, ts);
    }

    data->touch.last_ms = k_uptime_get_32();
    data->touch.last_ts = ts;

    if (n < data->touch.count) {
        /* A finger lifted. */
        data->touch.settling = true;
        data->touch.lift_ts = ts;
    }

    /* Settled once settle-ms has passed. The touch reports every few ms, so
     * the latch clears on the first scan past it (settle-ms is bounded well
     * below the timestamps' wrap by a BUILD_ASSERT). */
    if (data->touch.settling &&
        raw_touch_elapsed(ts, data->touch.lift_ts) >= cfg->settle_ms * RT_TIMESTAMP_PER_MS) {
        data->touch.settling = false;
    }

    /* Motion is the mean of the movement of the fingers present in this
     * scan and the last one, so a finger landing or lifting makes no
     * jump. */
    uint8_t both = mask & data->touch.prev_mask;
    int32_t sum_x = 0, sum_y = 0, cx = 0, cy = 0, strength = 0;

    for (uint8_t i = 0; i < RT_CONTACTS_MAX; i++) {
        if (both & BIT(i)) {
            sum_x += (int32_t)data->in.at[i].x - (int32_t)data->touch.prev[i].x;
            sum_y += (int32_t)data->in.at[i].y - (int32_t)data->touch.prev[i].y;
        }
        if (mask & BIT(i)) {
            cx += data->in.at[i].x;
            cy += data->in.at[i].y;
            strength += data->in.at[i].strength;
        }
    }

    if (n != data->touch.count) {
        /* A new phase starts its own remainder. */
        data->touch.rem_x = 0;
        data->touch.rem_y = 0;
    }

    int movers = __builtin_popcount(both);
    int32_t mx = 0, my = 0;

    if (movers != 0) {
        sum_x += data->touch.rem_x;
        sum_y += data->touch.rem_y;
        mx = sum_x / movers;
        my = sum_y / movers;
        data->touch.rem_x = sum_x - mx * movers;
        data->touch.rem_y = sum_y - my * movers;
    }

    raw_touch_tap_track(cfg, data, mask, ts);

    if (n != 0) {
        /* The virtual finger starts where a phase starts, at the fingers'
         * centre, and then moves by the motion. Only a child chain's
         * listener sees it. */
        if (n != data->touch.count) {
            data->touch.vx = (uint16_t)(cx / n);
            data->touch.vy = (uint16_t)(cy / n);
        } else {
            data->touch.vx = (uint16_t)CLAMP(data->touch.vx + mx, 0, ZMK_RAW_TOUCH_COORD_MAX);
            data->touch.vy = (uint16_t)CLAMP(data->touch.vy + my, 0, ZMK_RAW_TOUCH_COORD_MAX);
        }
        /* Never zero: an all-zero sample is a single-contact release. */
        data->touch.vz = (uint8_t)CLAMP(strength / n, 1, UINT8_MAX);
        data->touch.chain = raw_touch_chain_for(cfg, n);
    }

    data->touch.count = n;
    data->touch.peak = MAX(data->touch.peak, n);
    data->touch.prev_mask = mask;
    memcpy(data->touch.prev, data->in.at, sizeof(data->touch.prev));

    struct raw_touch_scan scan = {
        .chain = data->touch.chain,
        .mask = mask,
        .ts = ts,
    };

    memcpy(scan.at, data->in.at, sizeof(scan.at));

    if (!data->touch.settling) {
        raw_touch_orient(cfg, mx, my, &scan.dx, &scan.dy);
    }

    raw_touch_deliver(cfg, data, &scan, ctx_known, ctx);
}

/* A contact driver's scan arriving long after the one before it - longer
 * than CONFIG_ZMK_RAW_TOUCH_STALE_SCAN_MS - cannot continue that touch: the
 * driver went silent (a failed bus, suspend, a lost all-up scan), and
 * measuring motion against positions from before the silence could jump
 * the pointer by up to the whole pad. So the stale touch ends first, as an
 * all-up scan at its last sample time would end it but with no tap, and
 * the new scan lands as a fresh touch. Measured on the uptime clock at
 * arrival, which unlike the 16-bit sample time cannot wrap within any
 * silence that matters. */
static void raw_touch_end_stale_touch(const struct raw_touch_pad_config *cfg,
                                      struct raw_touch_pad_data *data) {
    if (!data->touch.active ||
        k_uptime_get_32() - data->touch.last_ms <= CONFIG_ZMK_RAW_TOUCH_STALE_SCAN_MS) {
        return;
    }

    LOG_DBG("Raw touch pad %d: scans resumed after a silence; ending the touch", cfg->pad_id);

    struct raw_touch_scan scan = {
        .chain = data->touch.chain,
        .mask = 0,
        .ts = data->touch.last_ts,
    };

    data->touch.candidate = false;
    data->touch.count = 0;
    data->touch.prev_mask = 0;
    raw_touch_deliver(cfg, data, &scan, false, false);
}

/* An event of a contact driver's scan (zmk/raw_touch/contact.h). A scan
 * ends after as many contact events as its begin event announced - not on
 * the sync flag, which the idle filter clears when the listener's callback
 * runs before this one. */
static void raw_touch_contact_event(const struct raw_touch_pad_config *cfg,
                                    struct raw_touch_pad_data *data, struct input_event *evt) {
    if (evt->code == ZMK_RAW_TOUCH_SCAN_BEGIN) {
        /* A begin opens a new scan and drops one that never completed: its
         * remaining events were lost on the way (a split relay reports
         * with K_NO_WAIT). */
        data->in.mask = 0;
        data->in.remaining = (uint8_t)CLAMP(evt->value, 0, ZMK_RAW_TOUCH_CONTACT_ID_MAX + 1);
        data->in.receiving = true;
        data->group[0].open = false;
    } else if (!data->in.receiving) {
        /* A contact of a scan whose begin event was lost. */
        return;
    } else {
        uint8_t id = (uint8_t)(evt->code >> 8);

        if (id < cfg->max_contacts) {
            data->in.at[id] = (struct raw_touch_point){
                .x = (uint16_t)(evt->value & ZMK_RAW_TOUCH_COORD_MAX),
                .y = (uint16_t)(((uint32_t)evt->value >> 16) & ZMK_RAW_TOUCH_COORD_MAX),
                .strength = (uint8_t)(evt->code & 0xFF),
            };
            data->in.mask |= BIT(id);
        }
        data->in.remaining--;
    }

    raw_touch_group_event(data, 0);

    if (data->in.remaining == 0) {
        bool ctx;
        bool known = raw_touch_group_close(data, 0, &ctx);

        data->in.receiving = false;
        raw_touch_end_stale_touch(cfg, data);
        raw_touch_scan_arrived(cfg, data, data->in.mask, known, ctx);
    }
}

/* The module version of the half that owns a relayed pad, announced ahead
 * of each touch's first sample (see zmk/raw_touch/split_stamp.h) and
 * republished in that pad's feature report slot, so a host reading the
 * report sees both halves' builds. Ignored for a local pad, whose slot
 * already carries this half's version: nothing should be able to talk a
 * central out of its own number. */
static void raw_touch_set_peer_version(const struct raw_touch_pad_config *cfg,
                                       struct raw_touch_pad_data *data, uint8_t version) {
    if (!cfg->relayed || version == data->peer_version) {
        return;
    }

    data->peer_version = version;
    LOG_INF("Raw touch pad %d is relayed from a half running module version %d.%d", cfg->pad_id,
            version >> 4, version & 0x0F);

    zmk_raw_touch_hid_set_feature_slot_version(cfg->feature_slot, version);
}

/* An event on the pad's own input device. */
static void raw_touch_input_event(const struct raw_touch_pad_config *cfg,
                                  struct raw_touch_pad_data *data, struct input_event *evt) {
    raw_touch_pay_owed_release(cfg, data);

    if (evt->type == ZMK_RAW_TOUCH_SPLIT_STAMP_TYPE) {
        switch (evt->code) {
        case ZMK_RAW_TOUCH_SPLIT_STAMP_CODE:
            /* The peripheral's sample time, sent just ahead of the sample's
             * sync (see zmk/raw_touch/split_stamp.h). Latest wins: if the
             * stamped sample's own sync were lost on the link, the next
             * sample's stamp supersedes this one instead of the stale one
             * misdating that sample. */
            data->stamp.value = (uint16_t)evt->value;
            data->stamp.pending = true;
            break;
        case ZMK_RAW_TOUCH_SPLIT_VERSION_CODE:
            raw_touch_set_peer_version(cfg, data, (uint8_t)evt->value);
            break;
        }
        return;
    }

    if (evt->type == ZMK_RAW_TOUCH_CONTACT_TYPE) {
        raw_touch_contact_event(cfg, data, evt);
        return;
    }

    if (evt->type != INPUT_EV_ABS) {
        /* Ignore everything else, including our own injected REL/KEY events. */
        return;
    }

    switch (evt->code) {
    case INPUT_ABS_X:
        data->in.at[0].x = (uint16_t)evt->value;
        break;
    case INPUT_ABS_Y:
        data->in.at[0].y = (uint16_t)evt->value;
        break;
    case INPUT_ABS_Z:
        data->in.at[0].strength = (uint8_t)evt->value;
        break;
    default:
        return;
    }

    raw_touch_group_event(data, 0);

    /* A single-contact sample ends on its sync event. That is the Z event
     * (see the README's driver requirements), and Z is checked as well
     * because the idle filter clears the sync flag of an event the
     * listener must not report: when the listener's callback runs before
     * this one, the sample's last event arrives here without the flag. An
     * all-zero sample is the release. */
    if (evt->sync || evt->code == INPUT_ABS_Z) {
        const struct raw_touch_point *p = &data->in.at[0];
        bool touched = !(p->x == 0 && p->y == 0 && p->strength == 0);
        bool ctx;

        /* Taken as known even after a lone event: a sample whose other
         * events were lost then reads as no context, rather than as the
         * chain's last one. */
        raw_touch_group_close(data, 0, &ctx);
        raw_touch_scan_arrived(cfg, data, touched ? BIT(0) : 0, true, ctx);
    }
}

/* An event on a child chain's device: the module's own virtual finger
 * coming back (raw_touch_forward()), or its own motion and taps. The
 * group's Z event finishes the scan pending on that chain. */
static void raw_touch_chain_event(const struct raw_touch_pad_config *cfg,
                                  struct raw_touch_pad_data *data, uint8_t chain,
                                  struct input_event *evt) {
    raw_touch_pay_owed_release(cfg, data);

    if (evt->type != INPUT_EV_ABS ||
        (evt->code != INPUT_ABS_X && evt->code != INPUT_ABS_Y && evt->code != INPUT_ABS_Z)) {
        return;
    }

    raw_touch_group_event(data, chain);

    if (evt->code != INPUT_ABS_Z) {
        return;
    }

    bool ctx;
    bool known = raw_touch_group_close(data, chain, &ctx);

    if (!data->pending.active || data->pending.scan.chain != chain) {
        return;
    }

    data->pending.active = false;
    raw_touch_finish(cfg, data, &data->pending.scan, known ? ctx : data->chain_ctx[chain]);
}

/* A zmk,raw-touch-fingers child, as a chain of its pad. */
#define RT_CHILD_CHAIN(node_id)                                                                    \
    {.dev = DEVICE_DT_GET(node_id), .fingers = DT_PROP(node_id, fingers)},
#define RT_CHILD_FINGERS_BIT(node_id) | BIT(DT_PROP(node_id, fingers))
#define RT_PLUS_ONE(node_id) +1

/* Every property is checked against the field that stores it, so an
 * out-of-range value fails the build instead of being truncated: the
 * feature slot stores resolution in one byte and the ranges in 16 bits,
 * and any pad may be the one the HID descriptor declares its signed
 * 16-bit logical maxima from (raw_touch_hid.c). pad-id uniqueness is
 * asserted across all pads in raw_touch_hid.c. */
#define RT_INST(n)                                                                                 \
    BUILD_ASSERT(DT_INST_PROP(n, pad_id) >= 0 && DT_INST_PROP(n, pad_id) < 8,                      \
                 "raw touch pad-id must be between 0 and 7");                                      \
    BUILD_ASSERT(DT_INST_PROP(n, tap_max_ms) >= 0 && DT_INST_PROP(n, tap_max_ms) <= 3000,          \
                 "raw touch tap-max-ms must be between 0 and 3000");                               \
    BUILD_ASSERT(DT_INST_PROP(n, tap_max_movement) >= 0 &&                                         \
                     DT_INST_PROP(n, tap_max_movement) <= 0x7FFF,                                  \
                 "raw touch tap-max-movement must be between 0 and 32767");                        \
    BUILD_ASSERT(!DT_INST_PROP(n, tap_click_while_scrolling) || DT_INST_PROP(n, tap_click),        \
                 "raw touch tap-click-while-scrolling requires tap-click");                        \
    BUILD_ASSERT(DT_INST_PROP(n, resolution) >= 0 && DT_INST_PROP(n, resolution) <= 255,           \
                 "raw touch resolution must be between 0 and 255");                                \
    BUILD_ASSERT(DT_INST_PROP(n, x_max) > 0 && DT_INST_PROP(n, x_max) <= 0x7FFF,                   \
                 "raw touch x-max must be between 1 and 32767");                                   \
    BUILD_ASSERT(DT_INST_PROP(n, y_max) > 0 && DT_INST_PROP(n, y_max) <= 0x7FFF,                   \
                 "raw touch y-max must be between 1 and 32767");                                   \
    BUILD_ASSERT(DT_INST_PROP(n, max_contacts) >= 1 &&                                             \
                     DT_INST_PROP(n, max_contacts) <= RT_CONTACTS_MAX,                             \
                 "raw touch max-contacts must be between 1 and 5");                                \
    /* Settle times compare 16-bit sample times, which wrap at 6.5 s. */                           \
    BUILD_ASSERT(DT_INST_PROP(n, settle_ms) >= 0 && DT_INST_PROP(n, settle_ms) <= 1000,            \
                 "raw touch settle-ms must be between 0 and 1000");                                \
    BUILD_ASSERT(                                                                                  \
        ZMK_RAW_TOUCH_POPCOUNT8_(0 DT_INST_FOREACH_CHILD_STATUS_OKAY(n, RT_CHILD_FINGERS_BIT)) ==  \
            (0 DT_INST_FOREACH_CHILD_STATUS_OKAY(n, RT_PLUS_ONE)),                                 \
        "raw touch pad children must each have a different `fingers`");                            \
    static const struct raw_touch_chain rt_chains_##n[] = {                                        \
        {.dev = DEVICE_DT_GET(DT_INST_PHANDLE(n, device)), .fingers = 1},                          \
        DT_INST_FOREACH_CHILD_STATUS_OKAY(n, RT_CHILD_CHAIN)};                                     \
    BUILD_ASSERT(ARRAY_SIZE(rt_chains_##n) <= RT_CONTACTS_MAX,                                     \
                 "raw touch pad has more children than finger counts");                            \
    static struct raw_touch_pad_data rt_data_##n;                                                  \
    static const struct raw_touch_pad_config rt_config_##n = {                                     \
        .dev = DEVICE_DT_GET(DT_INST_PHANDLE(n, device)),                                          \
        .pad_id = DT_INST_PROP(n, pad_id),                                                         \
        .max_contacts = DT_INST_PROP(n, max_contacts),                                             \
        .rotate_90 = DT_INST_PROP(n, rotate_90),                                                   \
        .x_invert = DT_INST_PROP(n, x_invert),                                                     \
        .y_invert = DT_INST_PROP(n, y_invert),                                                     \
        .tap_click = DT_INST_PROP(n, tap_click),                                                   \
        .tap_click_while_scrolling = DT_INST_PROP(n, tap_click_while_scrolling),                   \
        .tap_max_ms = DT_INST_PROP(n, tap_max_ms),                                                 \
        .tap_max_movement = DT_INST_PROP(n, tap_max_movement),                                     \
        .settle_ms = DT_INST_PROP(n, settle_ms),                                                   \
        .relayed = ZMK_RAW_TOUCH_PAD_IS_RELAYED(DT_DRV_INST(n)),                                   \
        .feature_slot = ZMK_RAW_TOUCH_FEATURE_SLOT(DT_INST_PROP(n, pad_id)),                       \
        .chains = rt_chains_##n,                                                                   \
        .num_chains = ARRAY_SIZE(rt_chains_##n),                                                   \
    };                                                                                             \
    static void rt_input_cb_##n(struct input_event *evt) {                                         \
        raw_touch_input_event(&rt_config_##n, &rt_data_##n, evt);                                  \
    }                                                                                              \
    INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_INST_PHANDLE(n, device)), rt_input_cb_##n);

DT_INST_FOREACH_STATUS_OKAY(RT_INST)

#define RT_CONFIG_REF(n) &rt_config_##n,
#define RT_DATA_REF(n) &rt_data_##n,

/* Every pad, for the entry points that arrive from outside a pad's own
 * input callback. Parallel arrays: same pad, same index. */
static const struct raw_touch_pad_config *const pad_configs[] = {
    DT_INST_FOREACH_STATUS_OKAY(RT_CONFIG_REF)};
static struct raw_touch_pad_data *const pad_data[] = {DT_INST_FOREACH_STATUS_OKAY(RT_DATA_REF)};

/* Runs in the input thread, for an event on a zmk,raw-touch-fingers
 * device. Unused in a build without one. */
static __maybe_unused void raw_touch_fingers_event(struct input_event *evt) {
    for (size_t i = 0; i < ARRAY_SIZE(pad_configs); i++) {
        for (uint8_t c = 1; c < pad_configs[i]->num_chains; c++) {
            if (pad_configs[i]->chains[c].dev == evt->dev) {
                raw_touch_chain_event(pad_configs[i], pad_data[i], c, evt);
            }
        }
    }
}

/* The zmk,raw-touch-fingers devices: no driver API of their own, they
 * exist so that a zmk,input-listener can name one and so the module can
 * send on it. Each gets an input callback for its groups coming back. */
#define RT_FINGERS_CALLBACK_DEFINE(dev, cb) INPUT_CALLBACK_DEFINE(dev, cb)
#define RT_FINGERS_CB_NAME(node_id) UTIL_CAT(rt_fingers_cb_, DT_DEP_ORD(node_id))
#define RT_FINGERS_DEV(node_id)                                                                    \
    BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_PARENT(node_id), zmk_raw_touch_pad),                        \
                 "a zmk,raw-touch-fingers node must be a child of a zmk,raw-touch-pad node");      \
    BUILD_ASSERT(DT_PROP(node_id, fingers) >= 2 &&                                                 \
                     DT_PROP(node_id, fingers) <= DT_PROP(DT_PARENT(node_id), max_contacts),       \
                 "raw touch `fingers` must be between 2 and the pad's max-contacts");              \
    DEVICE_DT_DEFINE(node_id, NULL, NULL, NULL, NULL, POST_KERNEL,                                 \
                     CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);                                   \
    static void RT_FINGERS_CB_NAME(node_id)(struct input_event * evt) {                            \
        raw_touch_fingers_event(evt);                                                              \
    }                                                                                              \
    RT_FINGERS_CALLBACK_DEFINE(DEVICE_DT_GET(node_id), RT_FINGERS_CB_NAME(node_id));

DT_FOREACH_STATUS_OKAY(zmk_raw_touch_fingers, RT_FINGERS_DEV)

/* Runs in the input thread, from inside a listener's processor chain. A
 * device that feeds no pad (a marked chain on some other pointing device)
 * matches nothing and is ignored. */
void zmk_raw_touch_scroll_mark(const struct device *dev) {
    for (size_t i = 0; i < ARRAY_SIZE(pad_configs); i++) {
        for (uint8_t c = 0; c < pad_configs[i]->num_chains; c++) {
            if (pad_configs[i]->chains[c].dev == dev) {
                atomic_set(&pad_data[i]->marked[c], 1);
            }
        }
    }
}

int zmk_raw_touch_tap_confirm(uint8_t pad_id) {
    for (size_t i = 0; i < ARRAY_SIZE(pad_configs); i++) {
        const struct raw_touch_pad_config *cfg = pad_configs[i];
        struct raw_touch_pad_data *data = pad_data[i];

        if (cfg->pad_id != pad_id) {
            continue;
        }

        /* Taken, not read, so a parked tap is emitted at most once. */
        k_spinlock_key_t key = k_spin_lock(&data->tap.park_lock);
        uint32_t until = data->tap.parked_until;
        uint8_t chain = data->tap.parked_chain;

        data->tap.parked_until = 0;
        k_spin_unlock(&data->tap.park_lock, key);

        if (until != 0 && (int32_t)(until - k_uptime_get_32()) >= 0) {
            LOG_DBG("Raw touch pad %d tap confirmed by the host", pad_id);
            raw_touch_emit_tap(cfg, data, chain);
        } else {
            LOG_DBG("Raw touch pad %d tap confirm with nothing parked", pad_id);
        }

        return 0;
    }

    LOG_WRN("Tap confirm for unknown raw touch pad %d", pad_id);
    return -EINVAL;
}

static int raw_touch_init(void) {
    /* The SoC's own id, published so a host can tell that the keyboard it
     * sees over USB and the one it sees over Bluetooth are the same
     * physical keyboard - the two transports share no other identifier.
     * Read once: it cannot change while this build is running.
     *
     * The buffer is the field's own width, so hwinfo can never return
     * more than fits; a SoC whose id is longer is truncated to its leading
     * bytes by hwinfo itself. A negative return (-ENOSYS on a SoC with no
     * HWINFO driver, or a driver-level failure) leaves the field all-zero,
     * which is the wire's "unknown" - not an error worth failing init
     * over, since nothing but host-side convenience depends on it. */
    uint8_t device_id[ZMK_RAW_TOUCH_DEVICE_ID_LEN];
    ssize_t device_id_len = hwinfo_get_device_id(device_id, sizeof(device_id));

    if (device_id_len > 0) {
        zmk_raw_touch_hid_set_feature_device_id(device_id, (size_t)device_id_len);
    } else {
        LOG_WRN("No hardware device id (%d); the feature report will report it as unknown",
                (int)device_id_len);
    }

    return 0;
}

SYS_INIT(raw_touch_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
