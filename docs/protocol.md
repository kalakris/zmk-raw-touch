# Wire format (protocol 5)

This document defines the HID reports `zmk-raw-touch` exchanges with a
host, for anyone implementing a host. [RawTouch](https://github.com/kalakris/rawtouch)
is the reference host for macOS. The protocol number is the only
compatibility contract between firmware and host; module and app
versions are diagnostic.

A pad reports **scans**: one scan is every finger on the pad at one
sample time, and one input report carries one scan. A pad with a
single-contact sensor (the Cirque Pinnacle) sends scans of at most one
contact; a multi-contact sensor up to five.

Like the rest of the repository, this specification is MIT-licensed.

## Host lifecycle

1. **Find the device.** Match HID collections with usage page `0xFF00`
   and usage `0x01` ([framing](#collection-and-report-framing)).
2. **Identify it.** Read the [feature report](#feature-report) and check
   its magic, protocol version, and `16 + 8 × N` length, and note each
   pad's `max_contacts`. Skip a device that fails; never send it a
   command.
3. **Acquire the lease** if `capabilities` bit 0 is set, once ready to
   generate events for gesture context ([host lease](#host-lease)).
4. **Renew the lease** at intervals no longer than half its timeout.
5. **Parse input reports** ([input report](#input-report)), closing a
   touch after about 150 ms of silence
   ([delivery and lost all-up reports](#delivery-and-lost-all-up-reports)).
6. **Confirm taps** on every pad whose geometry slot has orientation
   bit 3 set ([tap confirm](#tap-confirm)). This is required of a host
   that holds the lease: without it those pads produce no taps in
   gesture context while the lease is held.
7. **Release the lease** on exit.

## Collection and report framing

| Field | Value |
|---|---|
| Usage page | `0xFF00` |
| Usage | `0x01` |
| Report ID | `0x04` for input and feature reports |
| USB | A second HID interface, separate from the keyboard's |
| Bluetooth | Separate HID-over-GATT service instance |

The vendor usage pair is not unique to this project. A host **must read
and validate the feature report before interpreting input or acquiring
a lease on the device**: the four magic bytes, the protocol version, and the body
length must all match before a device is treated as this protocol, and a
device that fails the check must never be sent a lease command.
Discovery is protocol identification, not authentication.

All lengths and offsets below refer to report bodies. USB transfers
include a leading report ID; BLE uses the report-reference descriptor
and carries the body alone. Host HID APIs may expose the ID separately
or retain it in a returned buffer, so normalize framing before parsing.
In particular, macOS feature GETs have been observed ID-prefixed on USB
and bare on BLE.

## Input report

The body is **6 + 5 × K bytes**, where K is the number of contact slots:
the largest `max_contacts` among the keyboard's pads (1 to 5). A keyboard
whose pads all report one contact sends 11 bytes; one with a five-contact
pad sends 31. A host derives K from the body length as `(len - 6) / 5`, or
equivalently from the feature report, and must not hard-code it. All
multi-byte integers are little-endian.

| Offset | Bytes | Field |
|---|---|---|
| 0 | 1 | `pad_id`, 0–7 |
| 1 | 1 | `flags` |
| 2 | 1 | `seq`, per-pad counter incremented for each emitted report, wrapping modulo 256 |
| 3 | 2 | `timestamp`, device-side sample time in 100 µs units, wrapping every 6.5536 seconds |
| 5 | 1 | `contacts`: bit `i` set means contact `i` is down; 0 means every finger is up |
| 6 + 5 × i | 5 | Contact slot `i`, for `i` from 0 to K − 1 |

Each contact slot contains:

| Slot offset | Bytes | Field |
|---|---|---|
| +0 | 2 | `x`, unsigned raw coordinate |
| +2 | 2 | `y`, unsigned raw coordinate |
| +4 | 1 | `strength`, touch strength 0–255; not a calibrated force measurement, and its scale is the sensor driver's |

A slot whose `contacts` bit is clear is all zero and must be ignored. A
contact keeps its slot for as long as it stays down: slot `i` in
consecutive reports is the same finger while bit `i` stays set. Which slot
a newly landed finger takes is the sensor's decision; a host must not
assume that the lowest-numbered contact is the first finger or that set
bits are contiguous. Bits at or above a pad's `max_contacts` are never set
for that pad.

A report is a complete state, not a change: a finger missing from a
report has lifted, and a report whose `contacts` is 0 (the **all-up
report**) ends the touch. A **touch** runs from the first finger landing
to the all-up report.

Flag bits:

| Bit | Name | Meaning |
|---|---|---|
| 0 | reserved | Sent as zero. The `contacts` mask says which fingers are down. |
| 1 | `scroll_mode` | The pad's events for this scan reached a processor chain marked for gestures (the scroll marker). |
| 2 | `lease_held` | The selected sending endpoint held a live host lease when the report was produced. |
| 3 | `relayed` | The pad is on a split peripheral: its samples reached the central through ZMK's split input relay. |
| 4 | `relay_wireless` | Only with `relayed`: the split link that carried the samples was the wireless (Bluetooth) split transport. Clear means the wired split transport. |
| 5–7 | reserved | Sent as zero. |

`scroll_mode` is the **gesture context** of the scan. Which processor
chain handles a scan can depend on the number of fingers down: the
firmware sends each finger count's motion to the chain the keymap
configures for it, for example a pointer chain for one finger and a
marked chain for two. So within one touch, reports can move in and out of
gesture context as fingers land and lift. The all-up report carries the
context of the report before it.

`relayed` and `relay_wireless` describe how a pad's samples reached the
half that talks to the host, not the host link itself. Every report of a
relayed pad carries them, all-up reports and the trailing all-up report
included, with the link that delivered the pad's most recent samples. A
central with both split transports reports the one it has selected when
it processes the sample; it accepts peripheral events only from that
transport, so the two can disagree only for a sample already queued
inside the central at the instant it switches between cable and
wireless. A clear `relayed` bit means the pad is wired to the half that
talks to the host; a host needs to do nothing with it. Hosts must ignore
`relay_wireless` when `relayed` is clear.

While a lease is held, firmware emits one report per scan while any
finger is down (about 100 Hz per pad with the tested sensors), in pointer
and gesture context alike, and one all-up report when the last finger
lifts. It suppresses repeated all-up reports while the pad is idle. A
report in which some, but not all, fingers lifted is an ordinary report.

If the lease lapses mid-touch, firmware attempts one trailing all-up
report with `lease_held` clear and `scroll_mode` reflecting that scan's
context. It then stops sending until a lease is acquired again. The
trailing report goes only to the endpoint that received the touch; after
an endpoint switch or a disconnection, the previous host's silence
watchdog closes the gesture instead.

Hosts **must act on gesture context only while both `scroll_mode` and
`lease_held` are set**: in exactly those reports the firmware sends no
motion of its own for the pad. They must still handle transitions out of
those states: losing gesture context with the same fingers down ends the
gesture without momentum, and a trailing all-up report without the lease
bit cancels it **without momentum**, because the firmware's own fallback
has resumed. A finger lifting (fewer bits in `contacts`) is a normal end
of the gesture in progress, momentum included, even when the next report
is not in gesture context. Do not simply discard these transitions and
leave a gesture open.

Use the device timestamp for velocity estimation, with wrap handling;
USB/BLE arrival times can be batched. The timestamp is taken during
module processing, not read from the sensor. On a split relay it is
taken after events reach the central, unless the peripheral runs the
module's stamp processor, in which case it is the peripheral's own
clock. Pads may therefore be in different clock domains: hosts must keep
one timeline per pad and must not compare timestamps across pads.
Sequence gaps indicate reports missing from the delivered sequence; they
do not measure samples lost before the module produced a report.
Reconnects and endpoint changes also require resetting or reconciling
host timing state.

The firmware's own behaviour for each finger count (pointer, taps, wheel
fallback) is keymap configuration and is not part of the protocol. What
is: a finger count is in gesture context exactly when its reports carry
`scroll_mode`, and while the lease is held the firmware produces no
motion for it, so everything the host does with those reports is the
host's own.

## Feature report

Read with USB `GET_REPORT(FEATURE)` or the BLE feature characteristic
(report-reference type `0x03`). Its body is **16 + 8 × N bytes**, for
1–8 configured pads. A two-pad build is 32 bytes, or 33 including the
USB report ID. Hosts must support variable pad counts and must not
hard-code the two-pad length.

| Offset | Bytes | Field |
|---|---|---|
| 0 | 1 | `protocol_version`, 5 |
| 1 | 1 | `pads_present`, bit `p` set for pad ID `p` |
| 2 | 1 | `capabilities`, bit 0 = host lease supported, bit 1 = tap confirm supported; other bits reserved |
| 3 | 1 | `module_version` of the half answering, packed major.minor; 0 = unknown |
| 4 | 4 | `magic`, the ASCII bytes `R` `A` `W` `T` (`52 41 57 54`) |
| 8 | 8 | `device_id`, the SoC's hardware identifier; all-zero = unknown |
| 16 + 8 × i | 8 | Geometry slot `i` |

The magic is fixed and is what separates this protocol from anything else
that happens to sit on `0xFF00`/`0x01`. `protocol_version` stays at byte 0
in every version of the protocol, so a host can read it before it decides
which layout to parse. **Reject** a body whose magic differs, whose
protocol version is not one the host implements, or whose length is not
`16 + 8 × N`, and do not write a lease command to it.

`device_id` is the value Zephyr's `hwinfo_get_device_id()` returns for the
SoC — the FICR `DEVICEID` pair on an nRF52 — in the byte order hwinfo
returns it, zero-padded if the SoC reports fewer than eight bytes and
truncated if it reports more. It is stable for the life of the chip and
identical on every transport, which is what lets a host recognize that the
keyboard it sees over USB and the one it sees over Bluetooth are the same
keyboard; nothing else in either transport exposes a shared identifier.
All-zero means the firmware could not read one, which hosts must tolerate
along with every other value: **never reject or admit a device over this
field**. It is readable by any host that can read the feature report —
over Bluetooth, one that is bonded — so treat it as an identifier, not a
secret, and do not authorize anything on the strength of it. Note that a
board may already derive its USB serial number from the same hwinfo id
(the MoErgo Go60 does), in which case the two agree by construction.

For a valid firmware configuration, slots describe the present pads in
ascending pad-ID order. IDs need not be contiguous: a mask naming pads
0 and 3 has two slots, for pads 0 and 3. IDs are unique and less than 8:
the firmware does not build otherwise.

Recover the number of complete slots from the normalized body length as
`(len - 16) / 8` and read no more than `min(N, popcount(pads_present))`
slots. Valid bodies have the `16 + 8 × N` shape; a host that requires
exactly 32 bytes will refuse a one-pad or three-pad keyboard using the
same protocol.

Each slot contains:

| Slot offset | Bytes | Field |
|---|---|---|
| +0 | 1 | `resolution`, counts/mm; 0 = unknown |
| +1 | 1 | `orientation`: bit 0 swaps X/Y (`rotate-90`), bit 1 inverts X, bit 2 inverts Y; bit 3 = the pad parks gesture-context taps for host confirmation |
| +2 | 2 | `x_max`, unsigned little-endian |
| +4 | 2 | `y_max`, unsigned little-endian |
| +6 | 1 | `max_contacts`, 1–5: the most contacts this pad reports at once |
| +7 | 1 | `module_version` of the half that owns the pad, packed; 0 = unknown |

Orientation applies after reading raw coordinates: swap axes first,
then apply axis inversions. It applies to every contact of the pad alike.
The HID descriptor also declares coordinate ranges from one pad node; use
the per-pad feature slots when pads differ.

The input report's slot count K is the largest `max_contacts` in the
slots, so a host can size its parser from this report before the first
scan arrives.

Both module versions pack major in the high nibble and minor in the low
one: `0x01` is 0.1 and `0x10` is 1.0. Byte 3 is the half that answers the
report, the central. A slot's byte 7 is the half that owns that pad, which
for a pad relayed from a split peripheral is the peripheral — 0 until its
version announcement arrives. The peripheral announces before its first
sample after boot and before the next sample after a gap of at least 500 ms.
Treat both as diagnostic: `protocol_version` is the compatibility contract.

The configured pad count determines the descriptor's feature-report
length, and the largest `max_contacts` its input-report length. Adding or
removing a pad, changing the largest `max_contacts`, or upgrading across a
protocol version that changes either body therefore changes the report
map and requires a fresh Bluetooth pairing on hosts that cache it,
including macOS.

## Host lease

Check `capabilities` bit 0 before writing. The feature report accepts this
**4-byte command body** through USB `SET_REPORT(FEATURE)` or a BLE
feature-characteristic write:

| Offset | Bytes | Field |
|---|---|---|
| 0 | 1 | Command `0x01` |
| 1 | 1 | `0x01` acquire or renew; `0x00` release |
| 2 | 1 | Lease timeout in seconds; nonzero to acquire or renew, clamped to 5–120; ignored for release |
| 3 | 1 | Reserved, must be zero |

For example, `01 01 1e 00` requests 30 seconds and `01 00 00 00`
releases.

Send the four bytes alone, or zero-padded to the feature report's body
length (`16 + 8 × N`): Windows' `HidD_SetFeature`, and hidapi on
Windows, always write the declared length. Every padding byte must be
zero. Over USB, a leading report ID is accepted where the host API
includes it. BLE writes carry no report ID, and the command must arrive
in a single Write Request: the firmware rejects a write at any nonzero
offset, which is how the remainder of a long (prepared) write arrives,
so a padded body has to fit the link's ATT MTU.

Over Bluetooth, a link whose negotiated ATT MTU cannot carry the input
report (6 + 5 × K + 3 bytes, see [the input report](#input-report)) is
not leasable: an acquire or renewal on it is rejected with `Value Not
Allowed`, and the keyboard stays in Standard mode for that host. A K ≤ 2
keyboard fits the protocol's minimum MTU of 23. A host that negotiates a
larger MTU should do so before acquiring; an acquire refused before the
exchange succeeds once the exchange has raised the MTU. USB has no such
limit.

Invalid USB requests are stalled. BLE rejects a short body or nonzero
padding with `Invalid Attribute Value Length`, invalid fields with
`Value Not Allowed`, nonzero offsets with `Invalid Offset`, and writes
from a peer outside the bonded host profiles with `Write Not Permitted`.

A lease belongs to the USB endpoint or the specific BLE profile that
wrote it. It suppresses the firmware's gesture-context motion only while
that endpoint is selected. It covers all configured pads on that
endpoint, not an individual pad. Pointer-context relative motion, taps,
and key reports continue in both modes.

Hosts must renew at intervals no longer than half the effective lease,
and should release on a clean exit. Release is safe when no lease is
held. A lease lapses on expiry, USB detach/reset, disconnection of its
BLE profile, or an endpoint switch away from it, and ends on explicit
release. A lease already held by the newly selected endpoint can take
effect when switching to it. Switching back does not restore a lapsed
lease; the host must acquire it again.

Hosts must re-acquire leases after resume, reconnect, and device
re-enumeration. They should acquire a lease only when ready to generate
events for gesture context. RawTouch leaves the lease released when
disabled or when Accessibility permission is unavailable.

## Tap confirm

Check `capabilities` bit 1 before writing. A pad whose slot has byte +1
bit 3 set (`tap-click` with `tap-click-while-scrolling`) does not emit a
gesture-context tap by itself while a lease is held: when the last finger
of a touch that qualified as a tap by the firmware's own thresholds
lifts, it parks the tap for 400 ms, and a tap nobody confirms is never
emitted. A touch is one tap however many fingers it had; it is in
gesture context when the reports of its largest finger count were, and
the firmware sends the tap to that finger count's processor chain. **A host
that holds the lease must therefore confirm taps on such pads**; a host
that cannot should not acquire the lease on a keyboard that has one. It
confirms a tap with this **4-byte command body**, framed exactly like
the lease command:

| Offset | Bytes | Field |
|---|---|---|
| 0 | 1 | Command `0x02` |
| 1 | 1 | `pad_id` of the touch being confirmed |
| 2 | 2 | Reserved, must be zero |

A confirm with nonzero reserved bytes is rejected like an invalid lease
command. Otherwise the firmware honors the command only from the
endpoint that holds the lease, and ignores it without error from any
other endpoint. From the leasing endpoint it is also ignored without
error when nothing is parked or the window has passed, so a host may
confirm liberally. The 400 ms window is measured from the firmware's
all-up report and leaves room for a host to hold a confirmation briefly,
for example up to 200 ms while it waits to see whether a second tap
follows, plus the Bluetooth delivery of the report and the command. A new
touch on the pad drops a parked tap at once. A `pad_id` the keyboard
does not have is rejected. The host should confirm exactly the gesture-context touches that were not
catching a coasting momentum tail; the firmware's own `tap-max-ms` and
`tap-max-movement` still apply, so a confirmation can never produce a
tap the firmware's own detector would not have. The emitted tap enters
the pad's listener chain like any other, so what it does is the keymap's
decision. In Standard mode, and for pads without bit 3, taps are never
parked.

The RawTouch app additionally requires the touch to stay in gesture
context throughout, last no more than 300 ms, and move no more than
60 counts from touch-down on either raw axis. These are fixed host limits,
not protocol limits. They exceed the firmware defaults of 180 ms and
30 counts, but can reject taps allowed by larger firmware settings. A
missing all-up report or lapsed lease does not receive a confirmation.

## Delivery and lost all-up reports

Both transports use bounded queues shared by all pads, one entry per
report. Only the all-up report has to arrive: every other report restates
the pad's whole state, so losing one is healed by the next, including a
report in which some fingers lifted. When full, a queue evicts its oldest
report that is not an all-up report; queued all-up reports are never
evicted, and the report being transmitted has already left the queue. If
every queued entry is an all-up report, the incoming report is dropped,
even if it is one too. Queues preserve order among retained reports; a
new touch does not overtake an earlier queued all-up report.

- **USB:** transfer completion drains the queue. A busy interrupt
  endpoint defers a report without losing it, and a report whose write
  fails is written again on the next attempt. Suspending USB flushes the
  queue; new reports received while suspended are dropped and request
  remote wakeup. Bus reset, detach, and transport errors also flush
  pending reports.
- **BLE:** failed all-up notifications are retried at the head of the
  queue, 8 ms apart, for at most four attempts, except when the host has
  not subscribed (`-EINVAL`); those reports are dropped without retrying.
  A link whose ATT MTU is too small for the report is refused the lease
  ([host lease](#host-lease)), so it receives no reports; the firmware
  logs a warning. A keyboard
  with K = 2 or less fits the protocol's minimum MTU of 23; larger
  K needs the host to negotiate an MTU of at least 6 + 5 × K + 3 bytes,
  which the firmware's own limit (65 with Zephyr's defaults) allows.
  Queued entries are bound to the profile selected at enqueue time and
  are sent while that profile is the active BLE profile, even if output
  has since moved to USB. They are discarded as soon as another profile
  becomes active, whether or not that profile is connected (switching
  back does not revive them), and when their profile disconnects. Old
  reports are not forwarded to a different host.

These measures protect all-up reports during ordinary congestion; they
do not guarantee delivery. Link loss, power loss, endpoint changes,
exhausted retries, or a queue with no evictable entry can still lose
one.

**A host must close a touch after roughly 150 ms of report silence if
its last report had any contact down.** This watchdog is required on
both transports. Device removal and a trailing all-up report without the
lease bit should also close the current gesture. Absolute coordinates allow motion to
continue after a missing sample, but do not make dropped input or
transport latency irrelevant.

## Protocol versions

`protocol_version` at feature-report byte 0 decides how a host parses
everything else. Protocol 5 is this document. Protocol 4, which firmware
releases up to zmk-raw-touch 0.1 send, has the same feature report and
lease and tap-confirm commands, and an 11-byte input report of one
contact: `pad_id`, `contact_id`, `x`, `y`, `z`, `flags` (bit 0 =
touched), `seq`, `timestamp`; its specification is
[`docs/protocol.md` at v0.1.0](https://github.com/kalakris/zmk-raw-touch/blob/v0.1.0/docs/protocol.md).
A protocol-4 report is a scan with at most one contact, so a host can
support both by parsing it into that form.
