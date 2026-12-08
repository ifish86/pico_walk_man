# Vendored TinyUSB host port, patched for bulk throughput

Two files from TinyUSB's Raspberry Pi port, copied here and patched. The
build compiles these instead of the SDK's copies; `/home/chris/pico-sdk` is
left untouched.

| File here | Upstream |
|---|---|
| `hcd_rp2040_epx.c` | `src/portable/raspberrypi/rp2040/hcd_rp2040.c` |
| `rp2040_usb_epx.c` | `src/portable/raspberrypi/rp2040/rp2040_usb.c` |

Upstream version: TinyUSB **0.18.0**, commit `86ad6e56c` (see
`UPSTREAM-commit.txt`), as bundled with the Pico SDK at the path above.

The directory is named `rp2040` upstream, but this **is** the driver that
runs on the RP2350: the RP2350 reuses the RP2040's USB IP block, and the SDK
ships one TinyUSB port for both, built with `CFG_TUSB_MCU=OPT_MCU_RP2040`.
Confirm it from the build at any time:

```sh
find build -name 'hcd_rp2040*.o' -o -name 'rp2040_usb*.o'
```

## Why

Measured on hardware at M3: reading a track ran at **54.6 kB/s**, against a
hard ceiling of 64 kB/s. A CD needs 176.4 kB/s for real-time playback, so
the PSRAM anti-skip ring could only ever drain. See `docs/progress.md`.

The cause is endpoint allocation, not tuning. Stock,
`_hw_endpoint_allocate()` puts every non-control endpoint on one of the
hardware's "interrupt" endpoint slots:

- 64 bytes of DPRAM each, single buffered in host mode
- driven by the periodic scheduler, one buffer started per `bInterval`
- a bulk descriptor declares `bInterval = 0`, so that is one 64-byte packet
  per 1 ms USB frame: **64 kB/s**, and no chunk size can change it

EPX is the other path. `hcd_edpt_xfer()` kicks it with
`SIE_CTRL.START_TRANS`, after which the controller runs packets back to back,
double buffered, until it sees `BUF_CTRL_LAST`. That is how the hardware is
meant to do bulk, and it is already what control transfers use -- including
descriptor reads longer than 64 bytes, which is why the double-buffered EPX
path is known to work.

Upstream knows. There is an unmerged draft branch, `origin/rp2040-hcd-epx`,
whose `hcd_rp2040.c` carries the comment *"All non-interrupt endpoints use
shared EPX"* -- the same conclusion. It is a 532-line rewrite of the port
against a master that has moved well past 0.18.0, so it is not something to
graft onto the SDK's copy. The patch here is the same idea at a fraction of
the size.

## What is patched

`hcd_rp2040_epx.c`:

1. `ep_on_epx()`, `epx_owner` and `hcd_rp2040_epx_conflicts` added. The first
   replaces `ep == &epx` as the test for "is on the EPX hardware"; the second
   tracks which endpoint owns the shared registers.
2. `_hw_endpoint_allocate()` routes `TUSB_XFER_BULK` to the EPX registers and
   buffer, while still taking a pool slot so the endpoint keeps its own
   state. Interrupt and isochronous endpoints are untouched.
3. `_hw_endpoint_init()` preserves `next_pid` when re-initialising an
   endpoint it has seen before. EPX is re-pointed whenever it changes hands,
   and a bulk endpoint's DATA0/DATA1 toggle has to survive that -- the device
   tracks the toggle across transfers and drops a wrong-PID packet. The
   interrupt-register setup is now guarded by `ep_on_epx()`.
4. `hw_handle_buff_status()` dispatches buffer-status bit 0 to `epx_owner`
   rather than always to the control endpoint struct.
5. `hcd_init()` resets `epx_owner` and the conflict counter with the pool.
6. `hcd_edpt_xfer()` re-points EPX at the submitting endpoint when another
   one had it, and refuses the transfer if one is still running there.
7. `hcd_setup_send()` records that control has taken EPX back.
8. `hcd_device_close()` leaves the interrupt registers alone for an EPX
   endpoint -- its `interrupt_num` names a slot that belongs to nobody -- and
   hands EPX back to control.

`rp2040_usb_epx.c`:

9. `hw_endpoint_start_next_buffer()`'s `force_single` test keyed on endpoint
   number, which amounted to "anything but control is on an interrupt slot,
   so single buffer it". It now keys on the hardware the endpoint actually
   sits on, via `ep_on_epx_hw()`. This is what lifts bulk off the
   one-packet-per-frame ceiling.

And one hazard that change creates, closed in `hcd_edpt_xfer()`:

10. A double-buffered IN transfer that ends on a short packet in buffer 0
    leaves buffer 1 marked available. The next transfer on EPX would then hit
    `panic("ep %02X was already available")` in
    `_hw_endpoint_buffer_control_update32()` -- a hard hang, over a read error
    the firmware is otherwise equipped to retry. Since nothing is in flight at
    that point, the driver clears the leftover and counts it in
    `hcd_rp2040_epx_stale_avail` instead.

## Constraints this introduces

**One transfer at a time on EPX, across control and all bulk endpoints.**
They share one set of hardware registers. In this project nothing should ever
collide: `usbh` runs one control transfer at a time, enumeration finishes
before reading starts, and `disc.c` issues one SCSI command at a time. If
that ever stops being true, `hcd_rp2040_epx_conflicts` counts the refusals --
it is printed in `sector_read`'s report, and it should always read zero.

**Short packets in a double-buffered IN transfer.** If a device returns a
short packet in buffer 0, `_hw_endpoint_xfer_sync()` ignores buffer 1 and
ends the transfer, which surfaces to the caller as a residue. Upstream left a
`#if 0` block there with "couldn't figure out how to handle this case". This
was already the behaviour for control; it now applies to bulk. A READ CD data
phase is an exact multiple of 64 bytes (2352 x n), so it does not arise on a
clean read, and `sector_read.c` already treats a short transfer as "accept
the whole sectors received, then isolate". `hcd_rp2040_epx_stale_avail`
counts the times the driver had to clean up after one; it is printed in
`sector_read`'s report next to the conflict count.

## Rebasing on a new SDK

`CMakeLists.txt` checks the md5 of the SDK's two files against
`UPSTREAM-md5.txt` and fails the configure step if either has changed, so an
SDK update cannot silently leave this copy stale. To re-vendor: copy the two
files again, re-apply the nine changes above, and refresh
`UPSTREAM-commit.txt` and `UPSTREAM-md5.txt`.

Build against the stock port instead with `-DMEDIA_TINYUSB_EPX_BULK=OFF`,
which is how to get a baseline throughput number for comparison.

## What is deliberately NOT vendored, and the rule

`msc_host.c` has a known defect of its own: its enumeration chain is

```
config_test_unit_ready_complete()  -- TUR failed, so ->
  tuh_msc_request_sense(..., config_request_sense_complete)
config_request_sense_complete()    -- sense read OK, so ->
  tuh_msc_test_unit_ready(..., config_test_unit_ready_complete)
```

with TinyUSB's own comment conceding `TODO limit number of retries`. With no
disc loaded, TUR never starts passing and REQUEST SENSE always succeeds, so
neither `TU_ASSERT` trips and the loop never ends. `tuh_msc_mount_cb()` and
`tuh_mount_cb()` therefore never fire for an empty drive.

It is **not** vendored, and that is a decision rather than an omission.

The rule the two cases illustrate:

> **Vendor when there is no way to route around the problem from your own
> code. Work around when there is.**

| | Routable from our own code? | Outcome |
|---|---|---|
| 64 kB/s bulk ceiling | **no** — the limit is in endpoint allocation, below anything the application can reach. No chunk size, no retry policy, no amount of cleverness gets past one 64-byte packet per frame | vendored |
| unbounded TUR retry loop | **yes** — `tuh_msc_scsi_command()` needs only `p_msc->configured`, which is set when the endpoints open, well before the chain that hangs. So the drive can be discovered by *trying* it | worked around in `disc.c`, ~30 lines |

The first had no alternative: without it the PSRAM ring can only ever drain
and there is no CD player. The second has a cheaper alternative that is
already proven on hardware across every milestone since M2.

What vendoring `msc_host.c` would actually buy, measured rather than guessed:

- a bounded retry loop, closing the `TODO`;
- the endpoint contention behind `epx 1 conflicts` going from 1 per disc
  insertion to 0.

What it would **not** buy, despite an earlier claim in `disc.c` to the
contrary: unplug detection. `tuh_umount_cb()` fires for any device whose
`connected` flag is set, and that flag is set in `enum_request_set_addr()` at
SET ADDRESS -- the first step of enumeration, long before there is an
INQUIRY/TUR chain to get stuck in. `disc.c` has relied on that callback
correctly the whole time.

So the trade is one cosmetic counter against a third permanently vendored
file: upstream fixes stop reaching it, another hash to keep current, another
re-apply on every SDK bump. Not worth it. If the retry loop ever causes a
real failure rather than a counter reading 1, this is the place to revisit.
