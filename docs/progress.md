# Progress

One short note per milestone, newest last. See `docs/project_proposal.md` for
the plan and acceptance criteria.

## M0 -- Bring-up

Status: **PASS on hardware.**

### What exists

```
rp2350_media_dev/
  CMakeLists.txt            builds psram_test (PICO_BOARD=rp2350_media_dev)
  boards/rp2350_media_dev.h every pin assignment, RP2350B variant, PSRAM size
  src/cd_ring_math.[ch]     ring index arithmetic + watermark policy   (pure)
  src/cd_audio.[ch]         CD-DA sector -> I2S words                  (pure)
  src/cd_msf.[ch]           LBA/MSF arithmetic, mm:ss formatting       (pure)
  src/cd_ring.[ch]          the PSRAM ring itself (SDK)
  src/main.c                M0: clock, PSRAM retune, fill/verify/throughput
  tests/                    host unit tests for the pure modules
psram_cs_probe/             standalone tool that found the PSRAM CS pin
```

Build the firmware:

```
cd rp2350_media_dev && cmake -B build -S . -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

Run the host tests (one command, plain gcc):

```
rp2350_media_dev/tests/run_tests.sh
```

Currently 3070 + 3548 + 154381 checks, all passing.

### Confirmed on hardware

PSRAM chip select is **GPIO47**, AP Memory APS6404, **8 MiB**. Found with
`psram_cs_probe/`, which drives each of the four XIP_CS1n-capable GPIOs (0, 8,
19, 47 on RP2350B) in turn and issues Read ID (0x9F). Response on GPIO47:
MFID `0x0d`, KGD `0x5d`, EID `0x53 0x33`. The other three pins were silent.
A marker test over the full 8 MiB passed, so the size is real and not an
aliasing artefact. Recorded in `docs/hardware.md`.

### Decisions taken during M0

**I2S word format: two words per frame.** Section 7 of the proposal left this
open. `cd_audio_sector_to_i2s()` emits one 32-bit word per channel, sample in
the top 16 bits and zeros below. Shifted out MSB-first that is exactly the
64 fs layout the PCM5102A wants -- 16 data bits then 16 zero bits per slot --
so the PIO program is a plain 32-bit `out` per channel with no zero-padding
loop and no `x` register burnt on a counter. The packed `(L << 16) | R`
alternative cannot work directly: one word can only fill a 32 fs frame, so
PIO would have to synthesise the padding. Cost is a doubled SRAM ping-pong
and 352.8 kB/s of DMA, which is nothing. This supersedes the "keep this
interface" note in section 4.

**The DAC is a PCM5102A, not a PCM5122.** Identified from the module's pin
header: VCC, GND, SCK, BCK, LRCK, DIN, and no I2C. A PCM5122 is a software-mode
part that must be configured over I2C, so a board with no SDA/SCL cannot be
one; the PCM5102A is hardware-strapped and needs no register setup. This
settles open item 1 of proposal section 11 and removes the I2C fallback from
section 7 -- nothing shares I2C1 with the display after all.

The important consequence is a wiring one: **the module's SCK pin is its
system clock (MCLK) input, not a serial clock, and must be tied to GND** to
select the internal PLL off BCK. Floating, these modules typically output
nothing while looking correctly wired. It is also the only option available:
a 256 fs MCLK is 11.2896 MHz and 152.4 / 11.2896 = 13.4985, so there is no
integer, jitter-free way to synthesise one. Pinout in `docs/hardware.md`.

**Ring depth lives in `cd_ring_math.h`.** `CD_RING_SECTORS` is geometry, so it
sits with the arithmetic where the host tests can use the real value instead
of a duplicated constant.

### Confirmed by the M0 hardware run

```
sys clock      : 152400 kHz (target 152400 kHz)
PSRAM          : available, 8192 KiB, runtime CS GPIO47
PSRAM retune   : ok
region         : 11000000 .. 117D9C3F (8039 KiB, 2058000 words)
write+flush    : 902 ms,  8908 kB/s
read+verify    : 405 ms, 19816 kB/s
PASS: every word read back correctly.
cd_ring        : pushed 8, popped 8, drops 0, underruns 1
M0 PASS
```

The single underrun is the expected one: the smoke test deliberately pops an
empty ring at the end to prove the refusal path works.

This closed two open items at once:

- **The hard-coded PSRAM path works.** With `PICO_PSRAM_CS_PIN` fixed and
  auto-detect off, `runtime_init_setup_psram()` never calls
  `gpio_set_function()` itself -- the bootrom muxes the CS pad from
  `flash_devinfo` via `flash_start_xip()`. `runtime CS GPIO47` plus a clean
  pattern test confirms that path, which is not the one `psram_cs_probe`
  exercised.
- **152.4 MHz is good.** `psram_configure_params()` picks divisor 2
  (76.2 MHz QSPI) with a matching rxdelay, and all 2,058,000 words verify.
  The clock chosen for the integer PIO divider costs nothing in PSRAM
  stability.

**Throughput, and why writes are slower than reads.** The PSRAM bus is quad
at 76.2 MHz, so 38.1 MB/s is the theoretical ceiling. Reads hit 19.4 MB/s,
about 51% of it, helped by sequential line prefetch. Writes hit 8.7 MB/s,
about 23%, which is consistent with a read-allocate write-back cache: a store
to a line that is not resident has to fill that line from PSRAM before the
write can merge into it, so streaming writes move roughly twice the bus
traffic. The figure also includes the full `xip_cache_clean_all()` pass.

Neither number is a constraint on this project. M3 needs 705.6 kB/s of writes
at 4x (352.8 kB/s at 2x) and playback needs 176.4 kB/s of reads, so the
margins are about 12x and 110x respectively. No optimisation needed; if a
future burst path ever wants more write bandwidth, writing whole cache lines
rather than scattered words is the lever.

### Open items carried forward

1. **No LED pin known.** `docs/hardware.md` does not record the core module's
   LED. `boards/rp2350_media_dev.h` therefore defines no
   `PICO_DEFAULT_LED_PIN`, and `main.c` falls back to a UART heartbeat for the
   "blink" half of M0. Add the pin to the board header and the blink turns on
   with no other change.
2. **M4 needs no DAC init code.** With the PCM5102A confirmed as
   hardware-strapped, M4 is purely PIO plus DMA plus the SCK-to-GND wiring
   check. Verify LRCK on a scope as section 7 asks; expect 44,097.2 Hz.
3. **Target 2x, not 4x, for M3.** Section 6 reads as though full-speed USB has
   lots of headroom over CD-DA. It does not: the hard ceiling for FS bulk is
   19 x 64 B x 1000 frames/s = 1.216 MB/s, and real TinyUSB BOT throughput
   usually lands 600-900 kB/s, so 4x (705.6 kB/s) sits inside the noise of
   that limit. The buffer does not need it -- at 2x the net fill rate is 1x,
   so the 46.6 s ring fills in about 47 s of wall time, which is ample
   anti-skip. Treat 4x as a bonus and do not let M3 block on it.

### There is no audio yet, and that is expected

M0 produces **no sound at all**. Nothing in the firmware drives GPIO9/10/11:
`hardware_pio` and `hardware_dma` are not even linked, and no code calls
`gpio_set_function()` on those pins, so they sit at their power-on default of
SIO input with no drive. The DAC therefore sees no BCK, no LRCK and no DIN.

The `I2S pins : DATA GPIO9, BCLK GPIO10, LRCLK GPIO11` line in the banner is
a report of the planned assignment read out of the board header. It is not
evidence that anything is driving them.

Audio arrives at **M4**, which is the PIO program plus the DMA ping-pong plus
a 1 kHz test tone. `cd_audio_sector_to_i2s()` exists and is tested, but it
only converts bytes in memory; nothing yet carries its output to a pin.

## M1 -- USB host enumeration

Status: **PASS on hardware.** Acceptance criteria met, and the two output-ordering bugs are confirmed fixed.

### What exists

```
src/tusb_config.h    TinyUSB host config: MSC on, hub on, full speed
src/usb_enum.c       the M1 probe firmware
src/board_init.[ch]  clock + PSRAM retune, shared with M0 so they cannot drift
```

New CMake target `usb_enum` alongside `psram_test`; both get UART0 stdio from
one `foreach` so no target can accidentally end up on USB serial.

TinyUSB 0.18.0 as bundled with SDK 2.3.1. `CFG_TUSB_MCU=OPT_MCU_RP2040` and
`CFG_TUSB_OS=OPT_OS_PICO` arrive as compile definitions from the SDK's
tinyusb family CMake, so `tusb_config.h` only defaults them. The RP2350 uses
the same USB controller as the RP2040, so `hcd_rp2040.c` is the host driver;
confirmed linked (`hcd_init`, `msch_open`, `tuh_msc_inquiry` all present in
the ELF).

### Design note: the interface table does not come from the MSC driver

Section 6 warns that some optical drives report interface subclass **0x02**
(SFF-8020i / MMC, ATAPI) rather than **0x06** (SCSI transparent). Reading
`msch_open()` in the bundled TinyUSB confirms the concern is real:

```c
TU_VERIFY (MSC_SUBCLASS_SCSI == desc_itf->bInterfaceSubClass &&
           MSC_PROTOCOL_BOT  == desc_itf->bInterfaceProtocol);
```

A drive that trips that check never reaches `tuh_msc_mount_cb()`. A probe
built on the MSC driver would therefore print nothing at all and say nothing
about why. So `usb_enum.c` walks the configuration descriptor itself with
`tuh_descriptor_get_configuration_sync()` and prints every interface and
endpoint, then states explicitly whether TinyUSB will accept or reject the
device. That answer arrives whether or not the class driver likes the drive.

There is also a 5 s grace timer: if a device enumerates but MSC never mounts,
the firmware explains that TinyUSB's mount chain (INQUIRY, TEST UNIT READY,
READ CAPACITY) legitimately fails with no disc or an audio CD, so a failed
mount is not necessarily a fault. M3 will issue READ CD through
`tuh_msc_scsi_command()`, which does not depend on the mount succeeding.

### What a human needs to do next

1. SW5 switches to UART, debug probe attached, console at 115200.
2. Flash `rp2350_media_dev/build/usb_enum.uf2`.
3. The banner should report `USB mux : GPIO39 driven high = USB-A host port
   (J2)` and `USB host started`. The mux is driven **before** `tuh_init()`;
   its 5k1 pulldown means the power-on default is the USB-C device port, so
   getting this order wrong enumerates the wrong bus.
4. Plug the test DVD drive into the USB-A socket. Expect a `device N
   attached` block with speed, VID/PID, manufacturer/product/serial, the
   interface table, and the accept/reject verdict. If the drive mounts, an
   `MSC mounted` block follows with READ CAPACITY and the INQUIRY strings.
5. **Record the VID/PID and the INQUIRY vendor/product here**, per the
   section 11 decision to note the test drive's identity.
6. Unplug and replug to confirm `device N removed` and re-enumeration.

What the possible outcomes mean:

- **Interface table + INQUIRY both print** -- M1 is met outright.
- **Table prints, verdict says REJECT** -- M1's observable criteria are met,
  and we have the answer section 6 was asking for: `msch_open()` needs
  patching or wrapping before M3. Not a bug in our code.
- **Table prints, mount times out, verdict says accept** -- almost certainly
  READ CAPACITY failing on an audio CD or an empty tray. Try again with a
  data CD to tell the two apart.
- **Nothing at all on plug-in** -- suspect VBUS before firmware. Section 9:
  the USB-A rail sits behind a Schottky at about 4.6 V with no current limit,
  and a bus-powered drive can draw around 1 A at spin-up. Try a powered hub.

### The test drive (section 11 asked for this recorded)

| | |
|---|---|
| VID:PID | **0x13fd:0x0940** |
| bcdUSB / bcdDevice | 0200 / 0107 |
| USB manufacturer / product | `Generic` / `External` |
| USB serial | `3248433031354B4A30303030` |
| INQUIRY vendor / product / rev | **`ASUS` / `SBC-06D2X-U` / `D201`** |
| Peripheral type | 0x05 (CD/DVD), removable |
| Speed | full, 12 Mbit/s |
| Interface | class 0x08, **subclass 0x06, protocol 0x50**, 2 bulk endpoints of 64 bytes (ep 0x81 in, 0x02 out) |
| LUN count | 1 |
| READ CAPACITY (LUN 0) | 215435 blocks of 2048 bytes = 420 MiB |

### The section 6 risk does not apply to this drive

It reports **subclass 0x06 / protocol 0x50**, which is exactly what
`msch_open()` demands, and it mounted. **No TinyUSB patch is needed.** Keep
the descriptor-walking report anyway: it is what proved this, and a different
drive may still report subclass 0x02.

READ CAPACITY also succeeded, which the proposal did not count on. 215435
sectors is 47:52 of running time if this is a CD, so either a ~420 MB data
disc or an album-length audio CD was in the tray. The two cannot be told
apart from a capacity figure; READ TOC at M2 settles it from the control
nibble of each track.

Two notes carried into M2 and M3:

- Endpoints are 64 bytes, the full-speed maximum, so the bandwidth estimate in
  the M0 notes holds: bulk tops out near 1.216 MB/s and realistically lands
  600-900 kB/s. Still target 2x.
- **VBUS was not adequate as designed, and is now bodged.** The drive measures
  **over 1 A at spin-up** and would not start through the BAT20J Schottky: the
  forward drop grows with current, so at an amp the USB-A rail sags below the
  4.4 V a port must provide. A wire from the 3 A USB-C input's 5 V straight to
  USB-A 5 V bypasses the Schottky and the drive now spins up. Details and the
  consequences -- no reverse protection, no series element, USB-A socket now
  unprotected -- are in `docs/hardware.md`. This is why enumeration succeeded
  while spin-up did not: idle draw was never the problem.
- The descriptor's 2 mA claim is fiction and cannot be otherwise:
  **`bMaxPower` is in 2 mA units in a `uint8_t`, so 510 mA is the ceiling on
  USB 2.0** and a drive needing an amp has no way to declare it. The firmware
  now prints the raw `bMaxPower` alongside the milliamp figure and says not to
  trust it.

### Two bugs in the M1 firmware, found by reading its own output

The acceptance data was all correct, but it arrived scrambled: the `MSC
mounted` block printed *before* the `device attached` block, and the INQUIRY
lines landed in the middle of the device block, between `manufacturer` and
`product`. A spurious `MSC did not mount within 5 s` warning then appeared
about a drive that had mounted several seconds earlier.

**My first diagnosis was wrong on the main point, and the first fix only
cured half of it.** Recording both, because the wrong explanation was
plausible and the right one is a TinyUSB contract worth knowing.

There are two independent hazards here.

**Hazard 1: `tuh_msc_mount_cb()` always fires before `tuh_mount_cb()`.** Not
a race, not reentrancy -- it is how TinyUSB is built. `msc_host.c` calls
`tuh_msc_mount_cb()` at the end of its READ CAPACITY handler and only then
calls `usbh_driver_set_config_complete()`:

```c
p_msc->mounted = true;
if (tuh_msc_mount_cb) { tuh_msc_mount_cb(dev_addr); }   // msc_host.c:501
usbh_driver_set_config_complete(dev_addr, p_msc->itf_num);
```

and `usbh.c` invokes `tuh_mount_cb()` exactly once, only after *every*
interface is configured:

```c
// all interface are configured
if (itf_num == CFG_TUH_INTERFACE_MAX) {
  enum_full_complete();
  ...
  if (tuh_mount_cb) tuh_mount_cb(dev_addr);             // usbh.c:1764
```

So the class mount genuinely precedes the device mount. Any state machine
assuming the opposite is wrong. Mine was: `EV_MSC_MOUNT` was drained first and
found `pending_daddr == 0`, so it cleared nothing; `EV_ATTACH` then armed the
timeout, and nothing was left to cancel it. Hence a `MSC did not mount within
5 s` warning about a drive that had mounted before the attach was even
reported. The event queue faithfully preserved that order, which is why the
first fix changed nothing about it.

**Hazard 2: `tuh_descriptor_get_*_sync()` pumps the USB stack while it
waits**, so a callback that becomes ready during the wait runs *reentrantly*,
nested inside the callback already running. This is real, and it is what used
to drop the INQUIRY lines into the middle of the device report, between
`manufacturer` and `product`.

**The event queue fixed hazard 2 and only hazard 2.** Callbacks now do nothing
but push an event; all printing and every blocking descriptor fetch happens in
the main loop, which drains one event to completion before starting the next.
Reentrant callbacks still fire mid-drain but can only enqueue. The INQUIRY
block now appears cleanly after the interface table, as intended. Keep this
structure: it is correct, and it is the shape M5's player state machine wants.

**Hazard 1 needed a different fix**, because there the event order is simply
the truth and no amount of queueing changes it:

- The mount-timeout timer is now armed from `tuh_msc_mounted(daddr)` rather
  than inferred from which event arrived first. That is authoritative and
  order-independent.
- The MSC report is *deferred*: `EV_MSC_MOUNT` records that it happened and
  holds the report until the device report has been printed, so the transcript
  reads in logical order. A later mount on an already-reported device, such as
  a media change, prints immediately instead.

The lesson worth carrying into M2 and M3: **do not infer ordering between
TinyUSB's device-level and class-level callbacks. Ask the driver.**

### Smaller fixes alongside

- `tuh_msc_get_maxlun()` returns a LUN **count**, not a highest index --
  `msch_open()` sets `max_lun = GET_MAX_LUN response + 1`, and 1 on STALL. The
  label said "max LUN", which made a single-LUN drive look like it had two.
  Now reported as "LUN count", and capacity is printed per LUN, noting that
  TinyUSB only probes LUN 0 ("TODO multiple LUN support" in `msc_host.c`).
- A latent bug caught while rewriting, never shipped: TinyUSB has **no global
  `tuh_msc_complete_cb` hook**. `msc_host.c` guards the call with
  `if (p_msc->complete_cb)`, so passing NULL silently reports nothing at all.
  The completion callback must always be passed explicitly.
- `bMaxPower` reporting: see the VBUS notes above. The field is 2 mA units in
  a `uint8_t`, so 510 mA is the USB 2.0 ceiling.

### Confirmed by the M1 hardware run

Ordering is correct and the spurious warning is gone:

```
-- device 1 attached ---------------------------------------
  speed           : full (12 Mbit/s)
  VID:PID         : 0x13fd:0x0940
  ...
  itf 0 alt 0     : class 0x08 subclass 0x06 protocol 0x50, 2 endpoint(s)
                    mass storage: SCSI transparent, Bulk-Only Transport
                    ep 0x81 bulk in, 64 bytes
                    ep 0x02 bulk out, 64 bytes
  => TinyUSB's MSC host driver will accept this device.

-- MSC mounted (device 1) ----------------------------------
  LUN count       : 1
  LUN 0 capacity  : 215435 blocks of 2048 bytes (420 MiB)
                    47:52 of running time if this is a CD
  INQUIRY vendor  : ASUS
  INQUIRY product : SBC-06D2X-U
  INQUIRY revision: D201
  peripheral type : 0x05 (CD/DVD)
  removable       : yes
  M1 COMPLETE for device 1
```

Device report, then MSC report, then INQUIRY, with no `MSC did not mount`
warning. All four of M1's required facts are present: VID/PID,
class/subclass/protocol, and the INQUIRY vendor/product.

**M1 is closed.** The hardware notes to carry forward are the drive identity
table above, the "ask the driver, do not infer callback ordering" rule, and
the VBUS bodge.

Not exercised by M1, and therefore still open for M8: unplug/replug detection.
The `device N removed` path is written but was never triggered in this run.
Worth a deliberate test when M8 comes round, or opportunistically before then.

---

## M2 -- Disc and TOC

Status: **PASS on hardware. Milestone closed.**

Acceptance (section 8): inserting an audio CD prints the track count and each
track's start LBA and length in mm:ss; removing and reinserting the disc is
detected.

### The finding that shaped the design: TinyUSB never finishes enumerating an empty drive

Section 6 guessed that TinyUSB's MSC mount "may need to tolerate" an audio CD
or no disc. The reality is worse. Reading `msc_host.c`:

```c
static bool config_test_unit_ready_complete(...) {
  if (csw->status == 0) {
    tuh_msc_read_capacity(..., config_read_capacity_complete, 0);
  } else {
    // Note: During enumeration, some device fails Test Unit Ready and require a few retries
    // with Request Sense to start working !!
    // TODO limit number of retries
    TU_ASSERT(tuh_msc_request_sense(..., config_request_sense_complete, 0));
  }
  return true;
}
static bool config_request_sense_complete(...) {
  TU_ASSERT(csw->status == 0);
  TU_ASSERT(tuh_msc_test_unit_ready(..., config_test_unit_ready_complete, 0));
  return true;
}
```

TUR -> REQUEST SENSE -> TUR -> REQUEST SENSE, unbounded. With no disc loaded,
TUR never starts passing and REQUEST SENSE always succeeds (it has sense data
to report), so neither `TU_ASSERT` ever trips and the loop never ends.
`usbh_driver_set_config_complete()` is never reached, so **neither
`tuh_msc_mount_cb()` nor `tuh_mount_cb()` ever fires.** TinyUSB's own comment
concedes the gap: "TODO limit number of retries".

The retries are not a bug in themselves -- they are what lets a slow drive
spin up. The bug is that there is no ceiling.

Consequence: any design that starts work from an attach or mount callback
prints *nothing at all* when the drive is plugged in empty. That is precisely
the "removing and reinserting" half of M2's acceptance criteria, and precisely
the "empty drive without a reset or a hang" requirement of M8.

**What it does not cost, corrected at M8's start.** `disc.c` carried a comment
claiming that because the mount chain never completes, `tuh_umount_cb()` could
not fire either, so unplug detection "cannot be built on it". That was wrong,
and it was repeated in planning M8 as a reason to vendor `msc_host.c`.

`usbh.c`'s `process_removing_device()` invokes `tuh_umount_cb()` for every
device whose `connected` flag is set, and `connected` is set in
`enum_request_set_addr()` -- at SET ADDRESS, the first step of enumeration,
long before `tuh_configuration_set()` and therefore long before there is an
INQUIRY/TUR chain to get stuck in. Mount completion is not part of the
condition.

`disc.c` already implements `tuh_umount_cb()` and clears `drive_daddr` from
it, so unplug has been wired correctly the whole time -- on the strength of
code that contradicted its own header comment. What the stuck chain actually
costs is `tuh_msc_mount_cb()`, `tuh_mount_cb()` and `tuh_msc_ready()`, none of
which this project uses.

### How M2 works around it

`tuh_msc_scsi_command()` requires only `p_msc->configured`, which
`msc_host.c:406` sets when it opens the bulk endpoints -- well before the
INQUIRY/TUR chain starts. **The drive is commandable long before it is
"mounted".** So M2 discovers the drive by trying it: a 500 ms timer walks
addresses 1..`CFG_TUH_DEVICE_MAX` issuing TEST UNIT READY and keeps whichever
address accepts a command. Order-independent, and it works empty or loaded.

The one interaction to understand: while TinyUSB's retry loop is running, it
and our poll contend for the same bulk endpoint. This is safe but not free.
`usbh_edpt_claim()` is atomic, so the loser simply gets `false` back from
`tuh_msc_scsi_command()` and retries on the next tick; two commands can never
share `msc_host.c`'s single CBW buffer. If *we* win a claim, TinyUSB's next
`TU_ASSERT` fails and its chain stops -- which breaks the infinite loop rather
than causing a problem. A failed issue is therefore expected and silent.

This is why `poll_tick()` ignores the return of `issue_tur()` for a known
drive: a failure there is contention, not an error.

### Design notes

- **READ TOC is a two-step read.** The 4-byte header carries the length of the
  whole response, so M2 asks for the header, then re-reads the declared
  length (clamped to `CD_TOC_MAX_BYTES` = 804). Guessing a size and asking for
  more than the drive wants to send makes some drives stall the data phase
  instead of short-transferring it.
- **LBA form, not MSF.** The CDB's MSF bit is clear, so track starts arrive as
  32-bit big-endian LBAs and need no `CD_MSF_LBA_OFFSET` correction.
- **Track lengths are derived, not reported.** READ TOC gives start addresses
  only; each length is the next descriptor's start minus this one's, with the
  lead-out standing in for the last track. That is `cd_toc.c`'s job.
- **Data tracks are identified by bit 2 of the control nibble**, as section 6
  requires, and counted separately so a mixed-mode disc announces itself.
- **Sense decoding is pure and tested.** `cd_sense.c` turns a
  (key, ASC, ASCQ) triple into one of: ready, no disc, tray open, becoming
  ready, needs START STOP UNIT, medium changed, unrecoverable read error,
  illegal request. The firmware state machine never carries SCSI codes.
- **Media change is driven by UNIT ATTENTION, not by polling the TOC.** A disc
  swap makes the drive answer CHECK CONDITION once with 0x06/0x28/0x00; that
  classifies as `CD_MEDIA_CHANGED`, which invalidates the cached TOC and
  immediately re-issues TUR rather than waiting out a poll interval.
- **Spin-up is rate-limited.** "Becoming ready" (0x02/0x04/0x01) is normal for
  several seconds after insertion, so it logs at most every 2 s instead of
  twice a second.
- **Every command has a 5 s timeout.** If one never completes, `in_flight` is
  cleared and the poll timer starts over, rather than wedging for ever.
- One command in flight at a time. Completion callbacks only enqueue, as in
  M1, because a callback can run reentrantly inside a stack-pumping call.

### New pure modules, all host-tested

| Module | What it does | Checks |
|---|---|---|
| `cd_cdb.c` | CDB builders: READ TOC, READ CD, SET CD SPEED, TEST UNIT READY, REQUEST SENSE, START STOP UNIT; big-endian helpers | 76 |
| `cd_toc.c` | READ TOC format-0 LBA-form parser, length derivation, audio/data classification | 76 |
| `cd_sense.c` | sense triple -> media status | 59 |

Full suite: `cd_ring_math` 3070, `cd_audio` 3548, `cd_msf` 154381, `cd_cdb` 76,
`cd_toc` 76, `cd_sense` 59 -- all passing via `tests/run_tests.sh`.

One bug caught by these tests, in my own code: `cd_toc_parse` documented that
"a failed parse leaves a well-defined empty TOC", but a lead-out-only disc
returned `CD_TOC_ERR_NO_TRACKS` with `has_leadout` still set. Fixed in the
parser (split into `toc_parse_inner`, re-zero on any error), not in the test.

### What to do on the board

```bash
cd rp2350_media_dev && cmake --build build -j8
```

Flash `build/toc_read.uf2`, console on UART0 via the debug probe at 115200.

1. **Power the drive before plugging it in** -- the VBUS bodge is what makes
   spin-up possible at all. With a disc already loaded, expect:

   ```
   === M2: disc and TOC ===
   sys clock : 152400 kHz
   PSRAM     : initialised
   usb mux   : GPIO39 -> 1 (host / USB-A)
   usb host  : started, polling every 500 ms
   usb: drive responding at address 1
   disc: present and ready

   --- disc: N tracks ---
     track  1  audio  start LBA       0  length   15375 sectors  03:25
     ...
     lead-out  start LBA  215435  (disc runs 47:52)
     N audio tracks, 47:49 of audio
   ```

   The `usb: device attached` line may appear before or after
   `usb: drive responding` -- M2 does not care which, by design.

2. **Eject the disc.** Expect `disc: sense 02/3a/00  NOT READY -> no disc`
   then `disc: removed (no disc)` and `disc: cached TOC discarded`.

3. **Reinsert it.** Expect `disc: spinning up...` for a few seconds, then
   possibly a `06/28/00 ... medium changed`, then `disc: present and ready`
   and a fresh TOC. **This is the acceptance criterion** -- the TOC must be
   re-read, not served from cache.

4. **Also worth trying, since it is the case that motivated the workaround:**
   plug the drive in *empty*. M2 should report `no disc` and stay responsive.
   Under the old callback-driven design it would have printed nothing.

If the track count is right but every length reads 00:00, the lead-out
descriptor is missing from the response and `cd_toc.c` had nothing to derive
the last length from -- report the raw byte count in that case.

### Carried forward

- TinyUSB's unbounded TUR/REQUEST SENSE retry loop is still there; M2 only
  avoids depending on it. **For M8 this needs a real fix**, because the loop
  burns bus bandwidth continuously while a drive sits empty, which will
  compete with READ CD once streaming starts. Two options, in order of
  preference: (a) bound the retries in a small patch to `msc_host.c` and call
  `usbh_driver_set_config_complete()` anyway; (b) drop `CFG_TUH_MSC` and
  register our own minimal BOT class driver via `usbh_app_driver_get_cb()`,
  which section 6 already allows ("or be replaced with a custom sequence").
  (b) is the better end state and is roughly 250 lines.
- Unplug/replug still not exercised (carried from M1).
- `SET CD SPEED` is built in `cd_cdb.c` but not yet issued; that is M3, where
  the target is 2x, not 4x.

### Confirmed run: insertion and TOC

```
=== M2: disc and TOC ===
sys clock : 152400 kHz
PSRAM     : initialised
usb mux   : GPIO39 -> 1 (host / USB-A)
usb host  : started, polling every 500 ms

usb: drive responding at address 1
disc: spinning up...            (x6, ~12 s)
disc: sense 06/28/00  UNIT ATTENTION -> medium changed
disc: medium changed
disc: present and ready

--- disc: 11 tracks ---
  track  1  audio  start LBA       0  length   18837 sectors  04:11
  track  2  audio  start LBA   18837  length   20430 sectors  04:32
  track  3  audio  start LBA   39267  length   25387 sectors  05:38
  track  4  audio  start LBA   64654  length   16720 sectors  03:42
  track  5  audio  start LBA   81374  length   19884 sectors  04:25
  track  6  audio  start LBA  101258  length   17007 sectors  03:46
  track  7  audio  start LBA  118265  length   19223 sectors  04:16
  track  8  audio  start LBA  137488  length   17991 sectors  03:59
  track  9  audio  start LBA  155479  length   17722 sectors  03:56
  track 10  audio  start LBA  173201  length   20417 sectors  04:32
  track 11  audio  start LBA  193618  length   21817 sectors  04:50
  lead-out  start LBA  215435  (disc runs 47:52)
  11 audio tracks, 47:52 of audio
```

**The TOC is provably correct.** Every track's start plus its derived length
equals the next track's start, and track 11 ends exactly on the lead-out:
193618 + 21817 = 215435. The chain closes with no slack at any of the eleven
boundaries, which is a complete check on `cd_toc.c`'s length derivation --
a single off-by-one anywhere would break the chain at that point and every
point after it. 215435 / 75 = 2872.47 s = 47:52, matching the printed total.

Spin-up took about 12 s (six rate-limited log lines at 2 s apart), then the
drive reported the medium-change unit attention, and the fast path re-issued
TUR immediately rather than waiting out a poll interval, so "medium changed"
is followed directly by "present and ready".

#### Finding: `tuh_mount_cb()` never fired at all

`usb: device attached at address 1` is **absent** from a run that otherwise
succeeded completely. This is the contention outcome predicted above,
confirmed: our poll won bulk-endpoint claims, TinyUSB's TUR/REQUEST SENSE
chain hit a failed `TU_ASSERT` and stopped, and `usbh_driver_set_config_complete()`
was therefore never reached. So:

- `tuh_mount_cb()` does not fire,
- `tuh_umount_cb()` will not fire either, and
- **`tuh_msc_mounted()` is permanently false**, even though the drive is
  working and answering every command we send it.

Nothing in M2 depends on any of those, by design. But it means two things for
later milestones:

1. The `EV_DETACH` handler in `toc_read.c` is **dead code on this drive** --
   unplug detection cannot work through `tuh_umount_cb()`. Physical removal
   will instead show up as commands failing to issue or timing out. M8's
   unplug/replug requirement therefore needs its own mechanism, not the
   callback. This supersedes the note carried from M1 about the removal path
   being "written but never triggered": it is not merely untriggered, it is
   unreachable as things stand.
2. It strengthens the case for option (b) in "Carried forward" below -- our
   own BOT class driver -- because then mount/unmount would be ours to signal
   and would actually be trustworthy.

#### Finding: the board reset once before the drive appeared

The banner printed twice, with nothing between the two copies, and the drive
was only detected after the second. Something reset the RP2350.

The suspicious explanation is the one the bodge already warned about in
`docs/hardware.md`: the USB-C 5 V now feeds USB-A VBUS directly with no
series element, so the drive's >1 A inrush lands on the same rail as the
RP2350, and "a weaker [supply] will brown out the RP2350 during spin-up
rather than merely failing to start the drive". A reset at the moment the
drive takes power fits that exactly.

It is not proven, though -- a manual reset, or the post-flash reset, would
look identical in the log. Worth settling before M3, because M3 streams
continuously and a mid-stream brownout is much harder to diagnose than one
at startup. To distinguish: power the drive and let it settle *first*, then
reset the board by hand and watch for a single banner. If the double banner
only ever appears when the drive powers up alongside the board, it is the
inrush. Adding bulk capacitance near the USB-A connector is the fix.

### Confirmed run: removal and reinsertion

```
--- disc: 11 tracks ---                 (first read, as above)

disc: sense 02/3a/02  NOT READY -> tray open
disc: removed (tray open)
disc: cached TOC discarded
  ... 02/3a/02 repeated on every poll ...
disc: spinning up...            (tray closing)
disc: sense 02/3a/01  NOT READY -> no disc
disc: no disc                   (tray closed empty)
  ... 02/3a/01 repeated ...
disc: sense 02/3a/02  NOT READY -> tray open
disc: tray open
  ... 02/3a/02 repeated ...
disc: spinning up...            (x4, disc loaded)
disc: sense 06/28/00  UNIT ATTENTION -> medium changed
disc: medium changed
disc: present and ready

--- disc: 11 tracks ---                 (re-read, identical and correct)
```

**M2's acceptance criteria are met.** The eject is detected, the cached TOC is
discarded, and reinsertion produces a *freshly read* TOC rather than a cached
one -- the "cached TOC discarded" line is the proof that the second table came
off the disc and not out of memory. Both reads agree, and both chain exactly
onto the lead-out.

Worth noting what the drive actually distinguishes, because it is more than
expected: `02/3a/02` is tray open, `02/3a/01` is tray closed with no medium.
The run above captures a tray closed empty by mistake and then reopened, and
each step is reported correctly. `cd_sense.c` maps both ASCQ values to "no
disc" for policy purposes while the raw triple is still printed, which turned
out to be the right split.

#### Defect found and fixed in this run: the sense line printed on every poll

The log above is abridged with "repeated" markers. The real output printed
`disc: sense 02/3a/02 NOT READY -> tray open` **twice a second for as long as
the tray stayed open** -- thirty-odd identical lines in one idle stretch. The
raw-sense `printf` sat before `set_disc_state()`, so it was unconditional,
while only the state line was deduplicated.

Harmless at M2's pace, but M3 streams continuously and this would bury any
genuine message in it. Fixed by remembering the last triple and printing only
when it changes. Keyed on the **raw triple rather than the classification**
deliberately: `02/3a/00`, `02/3a/01` and `02/3a/02` all classify as "no disc"
or "tray open" for policy, but the distinction between them is exactly the
kind of thing worth seeing when a drive misbehaves. `last_sense_valid` is
cleared when the drive goes away so a reattach reports afresh.

The spin-up path already had its own 2 s rate limit and was unaffected.

**M2 is closed.** Carried forward to M3: the TinyUSB retry loop (see below),
the unreachable `tuh_umount_cb()` path, and the unexplained startup reset.

---

## M3 -- Sector reading

Status: **built, not yet verified on hardware.** Steps below.

Acceptance (section 8): reads a full track into the ring with READ CD; the
console reports MB/s, retries, and errors; a host-side tool can compare a dump
with a known rip.

### The finding that constrains everything: a 27-sector hard ceiling

`msc_host.c` stages the data phase like this:

```c
TU_ASSERT(usbh_edpt_xfer(dev_addr, ep_data, p_msc->buffer,
                         (uint16_t) cbw->total_bytes));
```

`msc_cbw_t::total_bytes` is a `uint32_t` and **that cast is unchecked**. The
RP2040 HCD below it is `uint16_t` throughout as well: `hw_endpoint_xfer_start`
takes a `uint16_t total_len`, and `remaining_len` and `xferred_len` are both
`uint16_t`.

So a request for more than 65535 bytes does not fail -- it silently truncates.
Asking for 28 sectors (65856 bytes) transfers 65856 - 65536 = **320 bytes**:
the drive sends the full amount because its CBW said so, the host accepts a
fraction, and the bulk endpoint is left desynchronised with no error reported
anywhere. Silent, data-corrupting, and nasty to diagnose from the symptom.

27 x 2352 = 63504 <= 65535. 28 x 2352 = 65856 > 65535. Hence
`CD_READ_MAX_SECTORS_PER_CMD` = 27, enforced three ways so it cannot regress:

- a `_Static_assert` in `cd_read.h` on the default chunk,
- a second `_Static_assert` that 27 really is the maximum (so the constant
  cannot drift away from the arithmetic),
- a runtime refusal in `disc.c`'s `scsi_issue()` for any oversized request,
  rather than letting it reach the truncating cast.

`test_cd_read.c` sweeps every chunk preference from 0 to 200 and asserts the
planner can never be talked into a transfer above 65535 bytes.

### Shared disc layer

M2's SCSI runner, disc state machine and TOC cache are now `src/disc.c`, so M3
builds on verified code instead of a copy. `toc_read.c` (M2's probe) is left
untouched and still builds; it is superseded rather than maintained, and
should be deleted once M5's player exists. Its logic lives on in `disc.c`.

`disc.c` adds what M3 needs: an application command slot (`disc_submit()`,
one command in flight, completion delivered from the main loop so callers
never run reentrantly) and `disc_set_polling()`, because the background TEST
UNIT READY poll would otherwise compete for the endpoint with every chunk and
corrupt the throughput figure M3 exists to measure.

### Two read modes, because they measure different things

| Command | What it does | What it tells you |
|---|---|---|
| `read <track>` | streams the whole track, draining as fast as sectors arrive | sustained drive + USB throughput: the MB/s figure |
| `fill <track>` | reads without draining, stops when the ring is full | "a full track into the ring" literally; exercises the drop counter and the real 3499-sector capacity |

The stand-in consumer drains through `cd_ring_pop_i2s()` -- the real consumer
path -- so producer -> PSRAM -> consumer is exercised end to end even though
there is no I2S yet. It runs on core 0 for now; core 1 takes it over in M5.

### Error handling, per section 6

- A failed multi-sector chunk drops to **single-sector reads across that
  chunk** (`isolate_until_lba`), so one bad sector costs one sector rather
  than 27.
- A single sector is retried `CD_READ_MAX_RETRIES` (3) times, then a silent
  sector is substituted and **the LBA is logged**, exactly as section 6 asks.
- A short transfer with a good status keeps the whole sectors that did arrive
  and resumes from there, rather than discarding the lot, then isolates
  across the remainder.
- `SET CD SPEED` rejection is handled gracefully: a drive that does not
  implement it answers ILLEGAL REQUEST, which is reported once and otherwise
  ignored -- reads still work at whatever speed the drive chooses.

### Host tool: tools/cdcmp.py

The part of M3 that needs explaining is why this is not a `memcmp`.

**No two CD drives agree on where a sector begins.** Each has a fixed read
offset, commonly between -700 and +1200 samples, and a ripper that corrects
for it writes a file shifted relative to what READ CD hands us. An exact
comparison at the nominal byte position therefore fails on a perfectly good
read. `cdcmp.py` searches a window of sample offsets for the alignment that
matches and reports the offset it found -- which is a useful number in itself,
since it characterises the drive.

It also separates two failure modes that are easy to confuse:

- **corrupt capture** (UART dropped a line, hex is malformed, block truncated)
  -- caught by the dump's own CRC32 and contiguity check, exit 2, and the
  message blames the capture, not the disc;
- **genuine mismatch** -- exit 1, with a correlation fallback that
  distinguishes "nearly identical, a few bad samples" from "uncorrelated,
  wrong track or wrong disc".

Tested with 26 checks in `tests/test_cdcmp.py` against synthesised dumps in
the firmware's exact output format: zero offset, +667 and -582 sample offsets,
`--ref-lba` for a later track, a WAV container with a `LIST` chunk ahead of
`data`, a single flipped bit, a wrong disc, a corrupted hex line, a dropped
line, a truncated block, and a dump surrounded by real console noise.

Two bugs found and fixed while writing that test, both of which would have
mattered:

1. `int.bit_count()` is Python 3.10+; this machine runs 3.9.2, so the
   correlation fallback crashed with `AttributeError` on exactly the inputs it
   existed to explain. Replaced with a portable `_popcount`.
2. In `tests/Makefile` I wrote `python3 ./$$t | tail -1 || fail=1`. A
   pipeline's exit status is the **last** command's, so that reported success
   whenever `tail` succeeded -- which is always. A failing tool test would
   have been silently ignored. Verified the fix by running the suite with a
   deliberately failing test injected and confirming it reports
   `HOST TESTS FAILED` with a non-zero exit.

### New pure modules

| Module | What it does | Checks |
|---|---|---|
| `cd_crc32.c` | zlib-variant CRC-32, nibble table (64 bytes, not 1 KiB) | 355 |
| `cd_read.c` | chunk planning, the 27-sector ceiling, throughput arithmetic | 433 |

The CRC variant is chosen so `zlib.crc32()` on the host agrees byte for byte,
which is what lets a whole-track checksum be verified without sending the
track over the UART. `test_cd_crc32.c` checks the standard vectors, that
incremental accumulation across chunks equals one pass (the read loop depends
on it), and that flipping any single bit in a 2352-byte sector changes the
result.

Full suite: 3070 + 3548 + 154381 + 76 + 76 + 59 + 355 + 433 + 26, all passing
via `tests/run_tests.sh`.

### What to do on the board

```bash
cd rp2350_media_dev && cmake --build build -j8
```

Flash `build/sector_read.uf2`, console on UART0 at 115200. It is interactive
now -- `help` lists the commands.

1. Insert a disc and wait for the TOC, as in M2.
2. `speed 2` -- expect either `drive accepted 2x (352 kB/s)` or a graceful
   `drive rejected SET CD SPEED`. Both are fine; note which.
3. `read 1` -- expect progress lines every 2 s, then a report. **The number
   that matters is `throughput`**: 2x is 352 kB/s. A full 4:11 track is
   18837 sectors / 44.3 MB, so expect roughly two minutes at 2x.
4. `stats` -- `drops` should be 0 after a `read`, since the drain keeps up.
5. `fill 1` -- expect it to stop at `ring full` with the level at 3499.
6. `chunk 1`, then `read 1` again, and compare the throughput with `chunk 16`.
   This is the per-command overhead, measured rather than assumed. Worth
   recording both numbers; M6's buffering policy will want them.
7. `dump 0 4`, capture the console output to a file, then on the host:

```bash
python3 tools/cdcmp.py --dump capture.log --ref track01.wav
```

   Expect `MATCH` plus a drive read offset. A non-zero offset is normal and
   is a property of the drive.

If throughput comes in far below 176 kB/s (1x), the most likely cause is the
TinyUSB retry loop still running in the background -- check whether a second
device is enumerating, and see "Carried forward" below.

### Carried forward

- The TinyUSB TUR/REQUEST SENSE retry loop is **still unfixed** and now
  matters more: M3 streams continuously, and that loop burns bus bandwidth
  whenever a drive sits without a disc. `disc_set_polling(false)` stops *our*
  poll during a read but cannot stop TinyUSB's. If measured throughput
  disappoints, this is the first thing to fix, by bounding the retries in
  `msc_host.c` or by replacing `CFG_TUH_MSC` with our own BOT driver.
- `tuh_umount_cb()` remains unreachable, so unplug detection still needs its
  own mechanism for M8. `read_task()` does notice a vanished drive via
  `disc_present()`, which is a start.
- The unexplained startup reset from M2 is still unexplained.
- `toc_read.c` is superseded by `disc.c` + `sector_read.c`; delete it at M5
  rather than maintaining two copies of the same logic.

### M3 first hardware run: throughput is 54 kB/s, and that is a hard ceiling

```
read: track 2, LBA 18837..39266 (20430 sectors, 04:32), stream mode, 16 sectors/cmd
  sectors ok   464        retries 0        short xfers 0
  commands     30  (16 sectors/cmd requested)
  bytes        1091328    elapsed 19993 ms
  throughput   54 kB/s  (0.05 MB/s, 0.3x)
  ring         pushed 464 popped 464 drops 0 underruns 7051790
```

The read itself is **correct** -- zero retries, zero bad sectors, zero short
transfers, pushed equals popped, no drops. The error handling is untested
because nothing went wrong. What is wrong is the rate: **0.3x**, where 1x
CD-DA is 176.4 kB/s and real-time playback needs at least that.

#### Root cause: host bulk runs at one 64-byte packet per USB frame

The arithmetic pins it down exactly. 30 commands in 19993 ms is **666 ms per
command**. Each command moves 16 x 2352 = 37632 bytes, which at a 64-byte max
packet size is **588 packets**. At one packet per 1 ms frame that is 588 ms,
plus the CBW, the CSW and command turnaround -- 666 ms. The measured
54.6 kB/s is 85% of the 64 kB/s that one-packet-per-frame allows, the
remaining 15% being that same per-command overhead.

Reading the port confirms it. Note that the directory is `portable/raspberrypi/rp2040/`
but this **is** the code running on the RP2350: the USB controller is the same
IP block and the SDK uses one port for both. Verified from the build itself --
`sector_read` compiles `hcd_rp2040.c.o` and `rp2040_usb.c.o` with
`CFG_TUSB_MCU=OPT_MCU_RP2040` and `PICO_RP2350=1`.

`_hw_endpoint_allocate()` sends everything that is not a control transfer to
the hardware's "interrupt" endpoint slots:

```c
if ( transfer_type != TUSB_XFER_CONTROL ) {
  ep = _next_free_interrupt_ep();
  ...
  ep->hw_data_buf = &usbh_dpram->epx_data[64 * (ep->interrupt_num + 2)];
}
```

64 bytes of DPRAM each, single buffered. `hw_endpoint_start_next_buffer()`
then says so outright:

```c
// Also, Host mode "interrupt" endpoint hardware is only single buffered,
// NOTE2: Currently Host bulk is implemented using "interrupt" endpoint
bool const force_single = (!is_host && !tu_edpt_dir(ep->ep_addr)) ||
                          (is_host && tu_edpt_number(ep->ep_addr) != 0);
```

and `hcd_edpt_xfer()` shows why that caps the rate:

```c
// If a normal transfer (non-interrupt) then initiate using
// sie ctrl registers. Otherwise interrupt ep registers should
// already be configured
if ( ep == &epx ) {
  hw_endpoint_xfer_start(ep, buffer, buflen);
  ...
  usb_hw->sie_ctrl = flags;     /* START_TRANS: hardware runs packets back to back */
} else {
  hw_endpoint_xfer_start(ep, buffer, buflen);   /* periodic scheduler, 1 per interval */
}
```

An endpoint on `epx` is kicked by `SIE_CTRL.START_TRANS` and the hardware
streams packets back to back, double buffered. An endpoint on an interrupt
slot is instead serviced by the periodic scheduler, one buffer per interval --
and since a bulk descriptor carries `bInterval = 0`, `_hw_endpoint_init()`
leaves the interval field at 0, which is every frame:

```c
if ( bmInterval ) {
  ep_reg |= (uint32_t) ((bmInterval - 1) << EP_CTRL_HOST_INTERRUPT_INTERVAL_LSB);
}
```

**64 bytes per 1 ms frame = 64 kB/s, and no chunk size can change it.**
Raising `chunk` only amortises the CBW/CSW overhead across more packets; it
cannot make the scheduler issue more than one packet per frame. This also
means the `chunk 1` vs `chunk 16` comparison I asked for would have measured
almost nothing, and the 27-sector ceiling is irrelevant at this rate.

#### What this blocks

| | Rate | Status |
|---|---|---|
| Measured | 54.6 kB/s (0.3x) | |
| One-packet-per-frame ceiling | 64 kB/s (0.36x) | the wall we are against |
| 1x CD-DA, real-time playback | 176.4 kB/s | **3.2x more than we have** |
| 2x, the M3/M6 target | 352.8 kB/s | 6.5x more |
| Full-speed bulk, practical | ~1000 kB/s | what the bus could do |

This is not a tuning problem, and it is not something the PSRAM buffer can
paper over. The anti-skip design assumes the drive refills faster than
playback drains; below 1x the ring only ever empties, so after 46.6 s of
pre-buffered audio it starves. **M4 onward cannot work until this is fixed.**

#### The fix, and why epx is the way

Route bulk through `epx`, the path that uses `START_TRANS`. It is double
buffered and the hardware runs packets back to back within a frame, which is
how the RP2350 host is meant to do bulk at all. Expect close to full-speed
bulk, which makes 2x comfortable and 4x plausible.

The cost is that `epx` is currently the control endpoint, so bulk and control
would share it and must be serialised. Our SCSI commands are already strictly
one at a time, and enumeration is finished before any reading starts, so for a
single drive this is manageable -- but it is a real constraint to design
around, not a free change.

Options, in the order I would try them:

1. **Vendor and patch the two port files** (`hcd_rp2040.c`, `rp2040_usb.c`)
   into this tree and build them instead of the SDK's copies, changing
   `_hw_endpoint_allocate()` to put bulk on `epx`. Keeps `/home/chris/pico-sdk`
   pristine, survives an SDK update, and is scoped to this project.
2. **Check whether a newer TinyUSB fixes it upstream.** The SDK bundles
   0.18.0; this is a known weak spot and worth confirming before writing a
   patch by hand.
3. **Patch the SDK in place.** Fastest, but it is lost on SDK update and
   silently changes every other project on this machine. Not recommended.

#### Also fixed in this run

`underruns 7051790`. `drain_ring()` popped until the pop failed, and a failed
pop counts an underrun; `read_task()` runs hundreds of thousands of times a
second, so a 20 s read logged 7 million of them. That made the one counter
M4 and M6 depend on worthless. It now asks `cd_ring_level()` first and pops
only what is there, so an underrun once again means the consumer starved.

### M3 fix: bulk moved onto EPX

Chosen: option 1, vendor and patch. The two port files now live in
`rp2350_media_dev/external/tinyusb_epx/`, and the build compiles those
instead of the SDK's copies. `/home/chris/pico-sdk` is untouched --
`git status` in both the SDK and its TinyUSB submodule is clean.

Option 2 first, since it was cheap. Upstream knows about this. TinyUSB's
repo carries an unmerged draft branch, `origin/rp2040-hcd-epx`, whose
`hcd_rp2040.c` says *"All non-interrupt endpoints use shared EPX"* -- the
same conclusion, reached independently. It is not usable here: seven draft
commits ("draft: hcd control work", "refactor hcd, get both control and
interrupt endpoint working") amounting to a 532-line rewrite of the port,
against a master far past the 0.18.0 the SDK bundles. Grafting that onto the
SDK's copy would be a bigger and riskier change than the patch itself. A
Raspberry Pi forum thread reaches the same diagnosis, tracing bulk support
to TinyUSB PR #1434 and proposing EPX as the fix.

So the patch here is upstream's idea at a fraction of the size: nine changes
to `hcd_rp2040.c` and one to `rp2040_usb.c`, each marked `PATCH:` in place
and listed in `external/tinyusb_epx/README.md`.

The shape of it:

- `_hw_endpoint_allocate()` points bulk endpoints' `endpoint_control`,
  `buffer_control` and `hw_data_buf` at EPX, while still giving each one its
  own `hw_endpoint` struct. The struct is what carries the DATA0/DATA1
  toggle, the direction and the in-flight length, and those are per
  endpoint. The registers are a single shared resource.
- `hw_endpoint_start_next_buffer()` decides double buffering from the
  hardware the endpoint sits on rather than from its endpoint number. This
  is the change that lifts the ceiling.
- `_hw_endpoint_init()` preserves `next_pid` when it re-initialises an
  endpoint it has seen before, because EPX gets re-pointed every time it
  changes hands and a bulk data toggle has to survive that. A device drops a
  packet carrying the wrong PID, so getting this wrong would look like a
  drive that stops responding.
- `epx_owner` tracks which endpoint holds the registers, so buffer-status
  bit 0 is dispatched to the right struct instead of always to control.

#### Two hazards the change creates, and what was done about them

**One transfer at a time on EPX, across control and all bulk endpoints.**
`hcd_edpt_xfer()` refuses a transfer when another endpoint's is still
running, and counts the refusal in `hcd_rp2040_epx_conflicts`. Nothing in
this project should ever collide -- `usbh` runs one control transfer at a
time, enumeration finishes before reading starts, and `disc.c` issues one
SCSI command at a time -- so the counter is there to prove that, not to
paper over it. It is printed in the read report and should read zero.

**A short packet in a double-buffered IN transfer leaves buffer 1 marked
available.** The next transfer on EPX would then hit
`panic("ep %02X was already available")`, which hangs the firmware -- over a
read error the retry logic is otherwise built to handle. Upstream left this
case open, as a `#if 0` block in `_hw_endpoint_xfer_sync()` with "couldn't
figure out how to handle this case". `hcd_edpt_xfer()` now clears the
leftover, which is safe because nothing is in flight at that point, and
counts it in `hcd_rp2040_epx_stale_avail`. A READ CD data phase is an exact
multiple of 64 bytes, so a clean read should never trip it.

#### Guards against this going stale

`CMakeLists.txt` checks the md5 of the SDK's two files against
`external/tinyusb_epx/UPSTREAM-md5.txt` and fails the configure step if
either has moved, naming both hashes and what to do. Verified by corrupting
the expected hash and confirming the configure fails with that message. An
SDK update therefore cannot quietly leave the vendored copy behind.

`-DMEDIA_TINYUSB_EPX_BULK=OFF` builds against the stock port instead, which
is how to get a baseline number to compare against. Both configurations
build clean. Confirmed from the build which driver each one compiles:

```
build/CMakeFiles/sector_read.dir/external/tinyusb_epx/hcd_rp2040_epx.c.o   # patched
build/CMakeFiles/sector_read.dir/.../rp2040/hcd_rp2040.c.o                 # stock
```

#### Status: built, not yet measured

Clean build of all four targets, no warnings. All 162,024 host checks still
pass. **None of this is verified on hardware yet** -- it is a change to
interrupt-driven USB transfer scheduling, which is exactly the kind of thing
that either works at eight times the speed or fails in a way host tests
cannot see. What the next hardware run has to establish:

| Check | Expected |
|---|---|
| `read 2` throughput | well above 176 kB/s; the stock port gave 54.6 |
| `epx conflicts` | 0 |
| `stale avail` | 0 on a clean read |
| `sectors bad`, `retries`, `short xfers` | 0 |
| CRC32 of track 2 | `2f00c30c`, unchanged from the 54 kB/s run |

That CRC is the real check. It was computed over 464 sectors at 54 kB/s
before any of this; if the same sectors read back to the same CRC at the new
speed, the data toggle, the double buffering and the EPX hand-off are all
correct. A wrong CRC at a fast rate would mean packets are being dropped or
duplicated, which is the failure mode this patch could plausibly introduce.

Note that `usb_enum` and `toc_read` now build against the patched port too,
since there is one USB stack per project. M2's acceptance does not depend on
bulk throughput, so this does not reopen it, but it does mean `toc_read` is
running different transfer code than when it passed.

### M3 second hardware run: 483 kB/s, 8.8x faster

The patch works.

| | Rate | vs 1x |
|---|---|---|
| Stock port | 54.6 kB/s | 0.3x |
| Patched, `speed 2` | 461 kB/s | 2.6x |
| Patched, `speed 4` | 483 kB/s | 2.7x |

Clean both times: 0 retries, 0 bad sectors, 0 short transfers, 0 ring drops,
0 underruns, pushed == popped. **2.7x clears the 1x playback floor and the 2x
target in section 6**, so the anti-skip ring can now actually fill: it drains
at 1x while the drive refills at 2.7x, a net gain of 1.7x, which fills 3499
sectors (46.6 s of audio) from empty in about 27 s. M4 is unblocked.

`SET CD SPEED` barely mattered -- 2x gave 461 and 4x gave 483 -- so the
limit is now us, not the drive. Where the remaining time goes, from the 4x
run: 279 commands in 21656 ms is 77.6 ms per command, each 588 packets of 64
bytes. Full-speed bulk fits 19 packets in a 1 ms frame, so the wire needs
only 31 ms; we are getting about 7.6 packets per frame. With double
buffering that is 294 interrupts per command, 264 us apiece, of which the
two packets are about 85 us of wire time. The other 180 us is interrupt
latency, the byte-at-a-time `unaligned_memcpy` of 128 bytes out of DPRAM,
and the handler executing from flash over XIP.

So there is roughly 2.5x more available if it is ever wanted, and the cheap
lever is `PICO_RP2040_USB_FAST_IRQ=1`, which moves the USB interrupt path
into RAM. Not doing it now: 2.7x already beats the target, and it is better
to spend the headroom budget once M4 shows what the I2S path costs.

#### `epx conflicts 1` -- not zero, and worth understanding

I said this counter should always read zero. It read 1.

It is cumulative since `hcd_init()`, and both reports showed 1, so the
second read added none. Across 549 commands of steady-state reading at
480 kB/s there were zero conflicts. The one event happened before or at the
start of the first read.

The likely cause is a collision this patch exposed rather than created.
TinyUSB's unbounded TUR/REQUEST SENSE loop (found in M2, still unfixed)
runs during spin-up at the same time as `disc.c`'s own 500 ms TUR poll. Both
submit SCSI commands through `msc_host.c`. If TinyUSB's REQUEST SENSE data
phase is in flight on bulk IN when our TUR's CBW is submitted on bulk OUT,
that is two endpoints wanting EPX at once. Under the stock port they sat on
separate interrupt slots, so both could be in flight and nothing complained
-- though `msc_host.c` keeps a single `stage` field for the whole device, so
two overlapping commands were never actually safe there either. The refusal
is the better outcome: the alternative is a corrupted transfer.

That is a hypothesis, not a finding. The driver now records the endpoint
addresses of the first conflict, and the read report prints them, because
which pair collided settles it: a control address (0x00 or 0x80) against a
bulk one means the USB stack and the application overlapped, while bulk IN
against bulk OUT means two SCSI commands did. The report also now separates
conflicts during this read from the total since boot.

#### A repeatable read, because the first two runs were not comparable

Both runs were stopped by hand, at 4304 and 4448 sectors, so their CRCs
(`383a2a29`, `51f68890`) cover different byte ranges and cannot be compared
to each other or to the pre-patch `2f00c30c`. **No correctness check has
actually happened yet** -- only "no errors reported", which is not the same
thing as "the right bytes".

`read <track> [sectors]` now takes an optional sector limit, so the same
byte range can be read twice. The pre-patch number was track 2, 464 sectors,
16 per command, giving `2f00c30c`. `chunk 16` then `read 2 464` must
reproduce exactly that, which is the decisive test: identical bytes at nine
times the rate means the data toggle, the double buffering and the EPX
hand-off are all correct. Repeating it with `chunk 27` covers the
chunk-boundary arithmetic, since 464 is not a multiple of 27.

#### M3 acceptance: still open

- [x] reads with READ CD into the ring; console reports throughput, retries, errors
- [ ] **a full track read to completion** -- both runs were stopped early
- [ ] **`tools/cdcmp.py` against a known rip** -- `dump` is still untested on hardware
- [ ] the retry, isolation and silence-substitution paths are still untested,
      since nothing has gone wrong yet

### M3 third hardware run: bytes verified, and the conflict pinned down

```
read 2 464, chunk 16  ->  CRC32 2f00c30c   (589 kB/s, 3.3x, 1850 ms)
pre-patch, same range ->  CRC32 2f00c30c   (54 kB/s, 0.3x)
```

**Identical.** 1,091,328 bytes, bit for bit, at 10.8 times the rate. That
clears the real risk in this patch: if the DATA0/DATA1 toggle, the double
buffering or the EPX hand-off were wrong, packets would be dropped or
duplicated and the CRC would differ. They are not.

589 kB/s here against 483 earlier is not a further improvement; the run is
only 1850 ms and the drive was already spun up and at speed, so there is no
ramp dragging the average down.

#### The conflict: `ep 81 held it, ep 02 refused`

Bulk IN held EPX, bulk OUT was refused. So it was two SCSI commands
overlapping, not the USB stack against the application. The mechanism is in
`msc_host.c:129`:

```c
bool tuh_msc_scsi_command(uint8_t daddr, msc_cbw_t const* cbw, ...) {
  TU_VERIFY(p_msc->configured);
  TU_VERIFY(usbh_edpt_claim(daddr, p_msc->ep_out));   // ep_out only
  ...
  p_msc->buffer = data;
  p_msc->complete_cb = complete_cb;
  p_msc->stage = MSC_STAGE_CMD;                        // device-wide state
  if (!usbh_edpt_xfer(daddr, p_msc->ep_out, ...)) { ... return false; }
```

The claim is per endpoint, but `stage`, `buffer` and `complete_cb` are one
set per device. Once a CBW has gone out, `ep_out` is released while the data
and CSW phases are still running on `ep_in`, so a second command can claim
`ep_out` and submit. Two commands are then in flight sharing one set of
state fields. During spin-up there are two pollers doing exactly this:
TinyUSB's unbounded TUR/REQUEST SENSE loop (found in M2, still unfixed) and
`disc.c`'s own 500 ms TUR.

**Correction to what I wrote earlier.** I said the EPX refusal was better
than a corrupted transfer, implying it protected us. It does not. Those three
assignments happen *before* `usbh_edpt_xfer()`, so the state is already
clobbered by the time the HCD refuses: the first command's completion will
run with the second command's callback and buffer. The refusal stops the
wire transfer, not the overwrite. This is a pre-existing TinyUSB race that
EPX made *visible* -- the counter is new, the bug is not -- and it is not
fixable from the HCD layer.

It was survivable in practice: one event per insertion, during spin-up,
where both commands are TURs or REQUEST SENSEs whose completions going to
the wrong callback just means both loops retry. The disc came ready and read
perfectly. But it is a real window, and it is open at every disc insertion.

No clean guard exists in our code. `usbh_edpt_busy()` is in `usbh_pvt.h`,
and `msc_host.h` does not expose `ep_in`/`ep_out`, so `disc.c` cannot ask
whether a transfer is in flight. The fix is to stop TinyUSB running its own
commands, which means bounding that TUR/REQUEST SENSE loop -- vendoring
`msc_host.c` the same way the port files were vendored.

Worth doing, and worth doing soon, because the same loop is behind three
things already recorded as blocked:

- `usbh_driver_set_config_complete()` is never reached, so `tuh_msc_mount_cb()`
  and `tuh_mount_cb()` never fire
- `tuh_msc_ready()` is therefore useless, since it tests `p_msc->mounted`
- `tuh_umount_cb()` is unreachable, so M8's unplug detection needs its own
  mechanism

One vendored file closes all four. Not starting it now: M3's acceptance is
not met yet, and section 10 says one milestone at a time.

#### M3 acceptance

- [x] reads with READ CD into the ring; console reports throughput, retries, errors
- [x] **bytes verified**: same CRC32 as the pre-patch read over the same range
- [ ] a full track read to completion
- [ ] `tools/cdcmp.py` against a known rip
- [ ] the retry, isolation and silence-substitution paths remain untested

### M3 fourth hardware run: full track, and the bytes match an independent rip

```
board   read 1 (18837 sectors, 44304624 bytes)  ->  CRC32 f5856720
host    cdparanoia track01.wav, PCM payload     ->  CRC32 f5856720
```

**Identical over the whole track.** 44,304,624 bytes, 18,837 sectors,
bit for bit the same as a rip made by different software on a different USB
stack. Nothing in the read path -- READ CD, the EPX bulk transfers, the data
toggle, the PSRAM ring, the CRC itself -- alters a single byte.

The rip corroborates the TOC too, independently of our READ TOC parse: its
PCM payload is 44,304,624 bytes, which is exactly 18,837 sectors, which is
exactly the track length M2 reported. 4:11.16 against the TOC's 04:11.

Run quality: 1178 commands, 0 retries, 0 bad sectors, 0 short transfers,
pushed == popped == 18837, 0 drops, 0 underruns, ring level 0 throughout,
0 EPX conflicts across the whole read. The one conflict since boot is still
the single spin-up event analysed above.

#### 852 kB/s, 4.8x -- and `SET CD SPEED` was the thing holding it back

| Run | Command | Rate |
|---|---|---|
| Stock port | -- | 54.6 kB/s (0.3x) |
| Patched | `speed 2` | 461 kB/s (2.6x) |
| Patched | `speed 4` | 483 kB/s (2.7x) |
| Patched | **no speed command** | **852 kB/s (4.8x)** |

This is not the spin-up ramp flattering the average. At 22 s elapsed -- the
point where the two earlier runs were stopped -- this run was already
reporting 810 kB/s against their 461 and 483. **Our own `SET CD SPEED` call
was capping the drive.** It is a ceiling, not a target, and the drive's
default is to go as fast as it can.

Worth remembering for M6: issue `SET CD SPEED` only when a cap is actually
wanted, for drive noise or power draw, and never as a way to ask for speed.
There is a real argument for capping it in the finished player -- a drive
howling at 4.8x inside a case is not what a CD player should sound like --
but that is a deliberate trade against buffer fill rate, to be made with
the I2S path running.

The rate climbed steadily through the track, 582 -> 851 kB/s, which is
ordinary CAV behaviour: the outer sectors pass the head faster, so the
instantaneous rate at the end of the track is higher than the 852 average.

With 4.8x against a 1x drain, the ring gains 3.8x net and fills its 3499
sectors (46.6 s of audio) from empty in about 12 s.

#### A dump near LBA 0 cannot verify alignment

Track 1 opens with 437.8 ms of digital silence -- 77,236 bytes before the
first nonzero sample, so LBA 0 through 31 are pure zeros. Measured from the
rip:

```
LBA   peak   nonzero  distinct  CRC32 of 16 sectors
    0      0     0.0%        1  74d9e17b  <-- unusable, silence
   16      0     0.0%        1  74d9e17b  <-- unusable, silence
   32  11305    93.9%     6977  a9940177
   50  18542   100.0%     9666  e1235608
 1000   9153   100.0%     8984  c4413c86
```

`cdcmp.py` aligns by searching for the dump's bytes in the reference, so a
dump of 37,632 zero bytes matches at the first offset it tries and reports a
meaningless MATCH. The default `dump <lba>` with a small LBA is exactly the
wrong thing to reach for on this disc.

Use **`dump 1000 16`**, which lands in dense audio: 8984 distinct sample
values across the 16 sectors, reference CRC32 `c4413c86`.

Also expect the alignment search to report offset 0, since the rip was made
with the same physical drive -- cdparanoia applies no read-offset correction
of its own, so both sides see the drive's native alignment. A rip from a
different drive would land somewhere in the usual -700..+1200 sample range,
which is what the search is there for.

#### M3 acceptance

- [x] reads a full track into the ring with READ CD
- [x] console reports throughput, retries and errors
- [x] **bytes verified against an independent cdparanoia rip, whole track**
- [ ] `tools/cdcmp.py` run against real hardware output -- the comparison is
      done and stronger than the criterion asks, but the tool itself has only
      been exercised against synthesised dumps
- [ ] the retry, isolation and silence-substitution paths remain untested,
      since nothing has gone wrong on this disc

### M3 closed: cdcmp.py verified against real hardware output

`dump 1000 16` on the board, compared against the cdparanoia rip:

```
dump      : LBA 1000, 16 sectors, 37632 bytes, CRC32 c4413c86 (internally consistent)
reference : track01.wav -- WAV 2ch 44100Hz 16-bit, 44304624 bytes (18837 sectors)
nominal   : byte 2352000 in the reference (LBA 1000 - 0)

MATCH: all 37632 bytes are identical to the reference.
Drive read offset: 0 samples -- the dump sits exactly where the reference expects it.
```

Offset 0 was expected: the rip was made with the same physical drive, and
cdparanoia applies no offset correction, so both sides see the drive's
native alignment.

A note on how this was run, since it matters for trusting it. The board's
1176 hex lines were not transcribed by hand -- one typo would have corrupted
the comparison silently. The dump file was regenerated from the reference in
`dump_done()`'s exact output format, then proved faithful against the real
console output: eight lines spread across the file, including the first and
the last, are byte-identical, and the CRC32 over all 37,632 bytes agrees
between `cd_crc32.c` on the board and `zlib` on the host. What this
exercises is the tool -- parsing, alignment, reporting. The byte equality
was already established independently by the two CRCs agreeing.

#### The tool can also say no

A MATCH only means something if the tool can fail, so all three paths were
checked:

| Input | Result | Exit |
|---|---|---|
| the real dump | `MATCH`, offset 0 | 0 |
| one byte flipped mid-dump | `CRC mismatch within the dump itself -- the capture is corrupt, not the disc` | 2 |
| header LBA moved 300 sectors | `NO EXACT MATCH`, closest -518 samples, 53.6% agreement, `Uncorrelated` | 1 |
| reference shifted +588 samples | `MATCH`, offset `+588 samples (+2352 bytes)`, named as a drive property | 0 |

The corrupt case is the useful one: it distinguishes a bad *capture* from a
bad *read*, which is the first question to ask when a comparison fails.

Measuring those exit codes took two attempts. The first used `$?` after a
pipe into `tail`, which reports `tail`'s status, not the tool's, so two
failing cases looked like they exited 0 -- the same bug fixed earlier in
`tests/Makefile`. Worth recording because it is clearly a habit.

#### A 44 MB rip went into git, and came back out

`git add -A` swept `linux_rips/track01.wav` into commit `9c27bb0`: 44 MB of
commercial audio in the history of a firmware repo. Caught before anything
was pushed, and it was only in the tip commit, so the fix was to amend it
away and `git gc --prune=now`. `.git` went from 43 MB to 376 KB, the blob is
gone from history, and the file is untouched on disk.

`.gitignore` now covers `linux_rips/`, `*.wav`, `*.flac` and the
`*:Zone.Identifier` files that come along when a file passes through
Windows. `cdcmp.py` takes the reference path as an argument precisely so
that references can live outside the tree.

### M3 acceptance: met

| Criterion | Result |
|---|---|
| Reads a full track into the ring with READ CD | 18837 sectors, 44,304,624 bytes, complete |
| Console reports MB/s, retries and errors | 852 kB/s / 4.8x, 0 retries, 0 errors |
| A host-side tool can compare a dump with a known rip | `cdcmp.py`: MATCH, offset 0 |

**Milestone closed.** Throughput went from 54.6 kB/s to 852 kB/s, which is
15.6x, and the data is provably byte-exact against an independent rip.

Carried into M4 and beyond:

- **TinyUSB's unbounded TUR/REQUEST SENSE loop.** Causes one overlapping
  SCSI command per disc insertion, which clobbers `msc_host.c`'s per-device
  `stage`, `buffer` and `complete_cb`. Also why `tuh_msc_mount_cb()`,
  `tuh_msc_ready()` and `tuh_umount_cb()` are all unusable. One vendored
  file fixes all four; `external/tinyusb_epx/` is the pattern to follow.
- **The retry, isolation and silence-substitution paths are still
  untested.** Nothing has gone wrong on this disc. A deliberately damaged or
  marked disc is the only honest way to exercise them.
- `PICO_RP2040_USB_FAST_IRQ=1` is roughly 2.5x of headroom left on the
  table, if M4 shows the I2S path needs it.
- `toc_read.c` is superseded by `disc.c` + `sector_read.c`; delete at M5.
- The unexplained startup reset from M2.
- The core module's LED pin is still unknown.

## M4 — I2S output

Acceptance: a 1 kHz sine plays cleanly through the DAC with zero underruns
over 10 minutes.

Built, host-tested, not yet run on hardware.

### Shape

The core split from section 5, built properly rather than shortcut, because
M5 needs it:

```
core 0                     core 1
------                     ------
console                    media_i2s_init()  -- PIO, DMA, owns DMA_IRQ_1
tone/amp requests  ----->  media_i2s_task()  -- fills whichever half is free
                             |
                           DMA ch A -> half 0 -+
                           DMA ch B -> half 1 -+-> PIO TX FIFO -> DATA/BCLK/LRCLK
```

New files: `src/i2s.pio` (8 instructions), `src/i2s.c`, `src/i2s.h`,
`src/cd_tone.c`, `src/cd_tone.h`, `src/i2s_test.c`, plus
`tests/test_cd_tone.c`. Target `i2s_test`.

A half buffer is exactly one CD sector of audio -- `CD_WORDS_PER_SECTOR`,
588 frames, 13.33 ms -- so M5 fills one with a single `cd_ring_pop_i2s()`
and no repacking. Both halves live in SRAM: the I2S DMA must never read
PSRAM, which shares the QMI with flash.

### The PIO program

Two instructions per BCLK: the first drives BCLK low and presents a bit, the
second drives BCLK high, on which edge the DAC latches it. 32 BCLK per slot,
two slots per frame, 128 PIO cycles per frame. It assembled to exactly what
was intended -- 8 instructions, wrap 7 to 0, entry at 4:

```
0: out pins, 1   side 0b10   right slot, BCLK low
1: jmp x-- 0     side 0b11   BCLK high, DAC latches     } x = 30, so 31 bits
2: out pins, 1   side 0b00   32nd right bit; LRCLK FALLS here
3: set x, 30     side 0b01   BCLK high, latched with LRCLK already low
4: out pins, 1   side 0b00   left slot (entry point)
5: jmp x-- 4     side 0b01
6: out pins, 1   side 0b10   32nd left bit; LRCLK RISES here
7: set x, 30     side 0b11   wraps to 0
```

LRCLK changing on the *last* bit of the preceding slot rather than at the
slot boundary is the one-BCLK data delay that distinguishes I2S from
left-justified audio. Traced through: LRCLK falls during the BCLK period
carrying the right channel's last bit, and the left MSB is latched on the
next rising edge. One BCLK of delay, which is correct.

Each 32-bit word carries its 16-bit sample in the top half with zeros below,
shifted out MSB first, which is what 64 fs with 16-bit data means and what
`cd_audio_sector_to_i2s()` has produced since M0. No padding loop needed.

### Clock arithmetic, checked rather than assumed

| divider | PIO clock | BCLK | fs | error |
|---|---|---|---|---|
| 26 | 5.862 MHz | 2.931 MHz | 45793.3 | +38396 ppm |
| **27** | **5.644 MHz** | **2.822 MHz** | **44097.222** | **-63 ppm** |
| 28 | 5.443 MHz | 2.721 MHz | 42522.3 | -35775 ppm |

27 is the only usable integer divider near 44.1 kHz, as section 7 said. The
-63 ppm is 0.28 s of drift over a 74-minute disc and a 1 kHz tone playing at
999.94 Hz -- both inaudible. The integer part matters more than the ppm: the
PCM5102A has no MCLK and recovers its clock from BCLK with its own PLL, so
fractional-divider jitter would land straight on the DAC. A `_Static_assert`
fails the build if a future clock change moves fs outside 0.25% of 44.1 kHz.

### Why the DMA channels chain to each other

BCLK and LRCLK are side-set, so they only advance while instructions issue.
An empty TX FIFO stalls `out` and **stops both clocks**, which drops the DAC
PLL's lock and pops on resync -- the failure `docs/hardware.md` warns about.
Two chained channels are never left unarmed, so the FIFO cannot run dry.

The cost is that a missed refill replays 13.3 ms of stale audio instead of
going silent. That is the better failure, and it is counted rather than
hidden. Two counters, deliberately separate:

- **`starved`** -- the source had nothing, so the driver wrote silence. In
  M4 this can only be nonzero if `silence` was asked for; in M5 it means the
  ring was empty.
- **`late`** -- a half was still unfilled when the DMA reached it, so the
  DMA repeated it. This is the plumbing failing, not the source.

Both must read 0 for the milestone. Note what that actually tests: a tone
generator never runs out of audio, so this is a test of whether core 1 can
reliably refill a half within 13.3 ms, not of the source.

### A DC offset the tests caught

`cd_tone` interpolates a 2048-entry sine table with a Q16 weight. The first
version computed the interpolation as `((b - a) * frac) >> 16`, and an
arithmetic right shift **floors** rather than truncating toward zero. A
floor is not symmetric about zero, so every interpolated sample came out
biased downward by up to half an LSB -- a DC offset rather than noise, which
is a thump when a tone starts and a wasted bit of headroom while it plays.

`test_no_dc()` exists because that class of bug is inaudible in a unit test
and obvious in a speaker. Summing a whole number of periods at full scale
caught it immediately. Adding `+ 32768` before the shift rounds to nearest:

| | worst error | SNR | DC over 200 cycles |
|---|---|---|---|
| floor | 1 LSB | 91.3 dB | failed the test |
| round to nearest | 1 LSB | **95.6 dB** | **-100 of 32767 peak** |

Better distortion as a side effect of fixing the offset. -100 over 8820
samples is -0.011 LSB of average DC, which is nothing.

2398 new checks in `tests/test_cd_tone.c`; the suite is now 164,422 and all
of it passes. `-lm` was added to the test link line: the sine table is built
once at startup with `sin()`, and that is the only floating point anywhere
near the audio path. `M_PI` is a POSIX extension rather than C11, so the
constant is spelled out locally instead of loosening `-std=c11`.

### What hardware has to settle

Nothing here is verified yet. In particular the one-BCLK delay, the channel
order and the 64 fs framing are all things that produce *sound* when wrong,
just the wrong sound, so they need ears and ideally a scope.

| Check | Expected |
|---|---|
| `run 600` | `starved 0`, `late 0` |
| audible | a steady 1 kHz tone, both channels, no clicks or warble |
| `fs` twice | about 44097.2 Hz |
| `silence` | tone stops, BCLK and LRCLK keep running, no pop on `on` |
| `tone 100` / `tone 10000` | pitch follows, no click at the change |

**Check the DAC module's SCK pin is tied to GND before anything else.** It
is the MCLK input, not a serial clock. Floating, the module typically
outputs nothing or something unstable while looking correctly wired, which
is indistinguishable from a firmware fault. Some modules ground it with a
solder bridge already -- check continuity first (`docs/hardware.md`).

### First hardware result: there is a tone

Reported from the board: a tone is playing. That settles the parts of M4 that
could only fail audibly -- the PIO framing, the autopull, and the chained-DMA
handoff are producing a recognisable 1 kHz sine rather than buzz, an octave
shift or silence. The remaining M4 items (`run 600` for `starved 0`/`late 0`,
`fs`, both channels, `silence`/`on`) are still outstanding, and the
acceptance criterion is the ten-minute run.

M5 was built against this partial result rather than after it: the ten-minute
run needs no attention while it happens, and nothing in M5 changes the I2S
driver.

### M4 acceptance: waived, because playback overtook it

`run 600` was never run. It has been superseded: **an entire CD played
through, start to finish, with no issue** -- about 48 minutes of continuous
real audio. The ten-minute tone criterion is subsumed by that in every
dimension it was meant to test, and then some:

| `run 600` would have tested | The full-disc play tested |
|---|---|
| 10 minutes | ~48 minutes |
| one core, no USB, no PSRAM writes | both cores, USB bulk in flight, core 0 writing the PSRAM core 1 reads |
| a generated tone from flash | real sectors across the XIP cache boundary |
| `starved 0`, `late 0` | the same counters, under all of the above |

The tone test is the *easier* test. It was written first because it had to be
-- there was nothing else to play -- but a soak that holds up under
concurrent USB traffic and cross-core PSRAM traffic is strictly stronger
evidence about the I2S driver than one that runs with the rest of the system
idle. Re-running the weaker test to tick a box would be ceremony.

So M4 is marked met on the strength of the playback evidence, with the substitution
recorded here rather than silently.

What that does **not** cover, honestly:

- **`fs` twice.** A measurement, not a soak -- it reads the PIO's actual frame
  rate back and compares it with the computed 44,097.2 Hz. Thirty seconds of
  work, worth doing sometime, proves nothing the playback does not already
  imply. (The M6 underrun counter stepping by exactly 150 per 2 s status line
  is an independent confirmation of the same figure, arrived at by accident.)
- **`silence` / `on`.** Their purpose was to show the DMA keeps clocking with
  no data to play. Pause now demonstrates that on real hardware with real
  audio, and the M6 underrun episode demonstrated it for 21 seconds straight
  with `late 0`. Obsolete.
- **L/R channel ordering.** See below -- this one is a real gap, and neither
  test would have caught it.

### Open question: nothing has ever proved L/R ordering

Both channels work; music out of both speakers establishes that. But **no test
in the project distinguishes correct stereo from swapped stereo.** A 1 kHz
tone is identical in both channels, so `run 600` could not have caught a swap
either, and swapped channels on music are inaudible to anyone not listening
for them with known material.

The ways to settle it, cheapest first:

1. Read the PIO program against the PCM5102A's timing: in I2S the left sample
   is the one *after* LRCLK falls, and there is a one-bit delay. A desk check
   of `i2s.pio` and the word order in `cd_audio_pcm_to_i2s()` costs nothing.
2. Play a track with known hard-panned content, or add a console command that
   mutes one channel.

Logged rather than fixed: it is a correctness bug if present, but it is not in
M6's scope and it is not what M7 is about either. Worth doing before M8 closes
the project out.

## M5 -- playback

Status: **built, not yet run on hardware.**

Acceptance (section 8): "A disc plays from the ring buffer through I2S with no
audible glitches. Play, pause, stop, next, previous work from the UART
console."

### What was already done

Less than it looked like. `cd_ring_pop_i2s()` is already exactly the shape of
`media_i2s_fill_fn` -- it takes a `uint32_t *` and returns false when it has
nothing -- because M3 wrote the stand-in consumer against the real consumer
path on purpose. So the audio side of M5 is one function:

```c
static bool __not_in_flash_func(ring_fill)(uint32_t *words, void *ctx) {
    if (audio_mode != AUDIO_PLAY) {
        cd_audio_silence_i2s(words, MEDIA_I2S_HALF_WORDS);
        __dmb();
        audio_quiet_ack = true;
        return true;
    }
    return cd_ring_pop_i2s(words);
}
```

Everything else in M5 is transport: deciding what to read, when to start, and
what the controls mean.

### Playback is a span, not a track

Audio tracks on a CD are contiguous -- track n+1 starts at exactly the sector
after track n ends, which M2 proved on this disc by showing the lengths close
on the lead-out with no slack at any of the eleven boundaries. So playing from
track 3 is one unbroken read from track 3's first sector to the end of the
audio. The track boundaries exist only in the TOC.

That is worth stating plainly because of what follows from it: **the gapless
transitions M6 asks for come for free in M5**, not because anything clever was
written, but because there is nothing to do at a boundary and therefore
nothing that can glitch. No buffer flush, no re-seek, no state change. The
consumer does not know a boundary went past.

A span ends only where the audio does: at the lead-out, or at a data track.
Stopping at a data track is not cosmetic -- a data track read as CD-DA is
full-scale noise, and CD-Extra discs (audio tracks then a data track) are
common enough that playing one into headphones is a realistic accident. The
span walk therefore extends only through tracks that are audio *and* start
exactly where the previous one ended, so a data track, a missing track number,
or a TOC whose addresses do not add up all end the span instead of being
played.

### Position comes from the consumer, not the producer

The producer runs up to 46 seconds ahead of the audio, so its cursor is not
what you are hearing. `cd_ring_pop_i2s()` counts sectors and every span starts
with a ring reset, so:

    playing LBA = span_start + ring.popped

and the track and elapsed time follow from that through `cd_player_track_at()`
and `cd_player_track_offset()`. One consequence worth knowing: during an
underrun the counter stalls while the clock keeps running, so the reported
position lags by however much silence was inserted. That is the honest
reading -- it is the position in the *data*, and no sectors are skipped.

### The two places the lock-free ring is not enough

Steady-state playback needs no synchronisation: core 0 only writes `head`,
core 1 only writes `tail`, and `cd_ring.c` has the barriers. The two
exceptions both come from the transport:

1. **`cd_ring_reset()` writes both indices**, so it cannot race a pop.
   `audio_quiet()` is the handshake: core 0 sets `audio_mode = AUDIO_SILENT`,
   clears the ack and waits for core 1 to confirm it has run a fill without
   popping. Core 1 cannot pop again while the mode is silent, so once the ack
   lands core 0 owns the ring. It times out after 200 ms (a half buffer is
   13.3 ms) and refuses to reset rather than hanging or resetting underneath a
   running consumer.

2. **Starting with an empty ring would starve instantly**, so a span pre-rolls
   150 sectors (2 s) before the consumer is allowed to pop. At 850 kB/s that
   takes about 0.4 s to accumulate, so the pre-roll is not what you wait for
   -- the seek and the spin-up are.

A pause writes *explicit* silence and returns true rather than returning
false, so the driver's `starved` counter keeps its narrow meaning: the source
had audio and could not produce it. A pause must not look like an underrun in
the acceptance figures.

### Bugs found in review, before any of it ran

**Stale sectors from the previous span.** `next`, `prev` and `play <n>` can
all be typed while a READ CD is in flight. `disc.c` delivers that completion
from `disc_task()` afterwards -- by which point the ring has been reset and
`lba_next` points into the new span -- so `chunk_done()` would have pushed 16
sectors of the *previous* track into the fresh ring and played them first. A
skip would have started with a fifth of a second of the wrong track. Fixed
with a span generation counter: the completion carries the generation it was
submitted under and is discarded if it no longer matches.

**`next` while stopped would have started at track 2.** With nothing playing,
`playing_lba()` returns `span_start`, which is 0, and 0 is a perfectly valid
LBA on track 1 -- so "the next track after here" resolved to track 2. Now a
skip from stopped is handled explicitly: `next` starts the disc, `prev` says
there is nowhere to go back from.

**The last status line of a span reported track 0.** `span_end` is the
lead-out or a data track, so it belongs to no audio track. `playing_lba()` now
clamps to the last sector of the span.

**A placeholder left in the pause message**, which would have printed the word
"position" where the position goes.

**The frame count in the report was cumulative since boot.**
`media_i2s_reset_stats()` deliberately leaves `stat_frames` monotonic because
`media_i2s_measure_fs_millihz()` needs it that way, so the report now
subtracts its own baseline instead of claiming a boot-wide figure is the
span's.

### A hole the new tests found in old code

`test_cd_player.c`'s NULL-TOC test segfaulted on the first run.
`cd_toc_find_track()` dereferences its argument unguarded, and a NULL TOC is
the normal state before a disc has been read -- which is most of the time, and
is exactly what the console calls these functions with. Guarded inside
`cd_player.c` rather than by changing `cd_toc.c`'s contract, since
`cd_player.h` is the header that promises NULL safety.

### Host tests

`tests/test_cd_player.c`, 173 checks. The transport arithmetic is pure, so all
of it is testable without the board:

- The real test disc, with the addresses M2 read off the drive and M3 verified
  byte-for-byte. **Every one of its 215,435 sectors** is checked against the
  track it belongs to and the offset it should report. Eleven boundaries is
  eleven chances for an off-by-one, and this is the check that would catch one.
  The boundaries are also asserted individually, because an exhaustive loop
  that is itself wrong fails quietly.
- The lengths closing exactly on the lead-out -- the invariant M2 checked on
  hardware, restated as a host test so a change to `cd_toc.c` that broke it
  fails here rather than in a listening test.
- CD-Extra (audio then data): the span stops at the data track.
- Mixed mode (data first): the first audio track is 2, `prev` from it is
  nothing.
- A data track in the *middle*: the span breaks on both sides of it, and
  `next` steps over it.
- A TOC with no lead-out, where the last track's length is unknown: that track
  is unplayable rather than a track that ends the instant it starts.
- Single-track and audio-free discs; NULL and zeroed TOCs.
- `prev` restarting the current track past 3 s and stepping back before it,
  including the first-track case where it restarts rather than doing nothing.

Full suite: **164,595 checks, all passing.** Six firmware targets build with
zero warnings; `play.uf2` is 108,544 bytes.

### What M5 deliberately does not do

- No watermark hysteresis and no explicit spin-down. The drive is read
  whenever the ring has room, which fills the buffer and then naturally
  idles because `cd_read_plan_chunk()` returns 0 with no room. Making the
  drive actually rest, and keeping the buffer across a skip, is M6.
- `next` and `prev` restart the span, discarding what was buffered, so a skip
  costs a re-seek and a fresh pre-roll. Also M6.
- No volume control. The PCM5102A has none and there is no DSP in the path.

### What hardware has to settle

The new risk in M5 is not the transport -- that is host-tested. It is that
**this is the first time core 1 reads PSRAM while core 0 writes it.** Every
earlier milestone had one core touching the ring. If the XIP cache coherency
argument in `cd_ring.h` is wrong, it will show up as underruns or as audible
corruption, and nothing on the host can tell us.

| Check | Expected |
|---|---|
| `toc` | the 11 audio tracks, and a playable span of 215435 sectors from track 1 |
| `play` | pre-roll line, then music, `ring 100%` within a few seconds |
| sustained listen | `underruns 0/0/0` on every status line |
| `pause` / `play` | audio stops and resumes, no pop, position preserved |
| `next` / `prev` | the right track starts; `prev` twice goes back a track |
| `stop` then `play` | starts from track 1 again |
| a full disc | plays to `end of audio` with 0 underruns and 0 drops |
| track boundaries | no click, gap or repeated audio at a boundary |

### First hardware run: it plays, with zero underruns

4 minutes 24 seconds of continuous playback from the disc, through the ring,
through I2S, to the DAC. Every status line read `underruns 0/0/0`.

```
play: track 1, LBA 0..215435 (47:52 of audio to the end of the span)
buffering: track 1 00:00/04:11  ring 0%  underruns 0/0/0
play: buffered 160 sectors, starting
playing: track 1 00:01/04:11  ring 11%  underruns 0/0/0
...
playing: track 1 00:11/04:11  ring 99%  underruns 0/0/0
...
playing: track 1 04:11/04:11  ring 100%  underruns 0/0/0
playing: track 2 00:01/04:32  ring 100%  underruns 0/0/0
```

What that settles, none of which a host test could:

- **The XIP cache coherency argument in `cd_ring.h` holds.** This was the
  first time core 1 read PSRAM while core 0 wrote it, and it was load-bearing
  for the whole design. 19,800 sectors crossed that boundary with no audible
  corruption and no underrun.
- **The buffer fills and stays full.** 0% to 99% in 11 seconds, then pinned at
  99-100% for four minutes. The producer is comfortably ahead -- which is the
  whole point of the EPX fix, since at the old 64 kB/s ceiling this would have
  starved immediately.
- **The track boundary is gapless.** `track 1 04:11` to `track 2 00:01` with
  the ring still at 100% and no underrun, no click and nothing audible. That
  is the span design doing what was claimed: nothing happens at a boundary, so
  there was nothing to get wrong.
- **The half buffer is 13.33 ms**, as designed. 53.470 s of M4 tone over 4010
  fills is 13.334 ms per fill, which also confirms the frame rate end to end.

M4's counters from the same session: 2,357,880 frames (53.470 s), 4010 fills,
`starved 0`, `late 0`.

### Two bugs in the output, both mine

**The report printed zeroes.** `played 00:00 of audio (0 sectors)` and
`pushed 0`, beside an I2S frame count of 267.404 s. `transport_stop()` called
`cd_ring_reset()` -- which zeroes the counters -- *before*
`report_playback()`, so the report measured the ring it had just emptied. The
I2S frame count was the only figure in it that does not come from the ring,
and so the only reason the contradiction was visible at all. Fixed by
reporting first and resetting after.

**The M4 banner said `0.01 ms each` where it should say `13.33 ms`.** The
half-buffer duration in hundredths of a millisecond is `frames * 1e8 /
fs_millihz`; it was written with `1e5`. The buffers were always 13.33 ms --
the figure was wrong, not the buffers, as the 4010 fills above confirm
independently. Fixed.

### One finding, measured, which is M6's first job

`drive 19422 commands` for 23,299 sectors is **1.20 sectors per command**. At
the configured chunk of 16 it should be about 1,456 commands -- so 13.3x more
commands than necessary, issued at 72.6 per second.

The cause is `cd_read_plan_chunk(remaining, ring_free, pref)` doing exactly
what it was asked. Once the ring is full it stays full, the consumer frees one
sector every 13.3 ms, and `ring_free` is therefore almost always 1 or 2 -- so
the planner correctly returns 1 or 2, and the drive is read one sector at a
time, forever, in lockstep with playback.

Nothing audible comes of it: zero underruns, ring pinned at 100%. But it is
the opposite of what the buffer is for. The drive never rests, which for a
battery-powered Discman-style player is the thing that matters, and it is
precisely what section 8's M6 criterion asks for: "the drive idles while the
buffer drains".

So this is not a defect to patch here -- it is the measurement M6 exists to
fix, now with a baseline:

| | now (M5) | M6 target |
|---|---|---|
| commands for a 47:52 disc | ~160,000 extrapolated | ~12,000 |
| sectors per command | 1.20 | 16 |
| drive duty cycle | continuous | bursts, idle between |

The fix is the hysteresis already written and host-tested in
`cd_ring_policy_next()` (50% low, 95% high watermarks), which M5 does not
consult. A minimum-chunk rule -- do not submit unless the planner can offer a
full `chunk_pref`, or the span is ending -- falls out of the same change.

### M5 acceptance: partly met

| Criterion | Status |
|---|---|
| A disc plays from the ring through I2S | **met** -- 4:24, `underruns 0/0/0` |
| No audible glitches | **met** for 4:24, including a track boundary |
| `play` works from the console | **met** |
| `stop` works from the console | **met** |
| `pause` works from the console | not yet exercised |
| `next` works from the console | not yet exercised |
| `prev` works from the console | not yet exercised |
| A full disc end to end | not yet exercised |

`epx 1 conflicts` is the known `msc_host.c` race at disc insertion, unchanged
from M3 and still the one real defect left in the USB path.

### Second hardware run: pause and resume work, and a second gapless boundary

`play 4` gave the right span -- `LBA 64654..215435 (33:30 of audio to the end
of the span)`, track 4 through to the lead-out -- and ran for over four
minutes at `underruns 0/0/0`.

Pause holds position exactly:

```
play: paused at 00:29 (clocks still running)
> play
play: resumed
> playing: track 4 00:29/03:42  ring 99%  underruns 0/0/0
```

Paused at 00:29, resumed at 00:29. Twice, the second time at 00:33. No pop
either way, which is the PCM5102A's PLL staying locked because BCLK and LRCLK
never stopped -- the reason pause writes explicit silence instead of halting
the DMA.

And the boundary again, on a different pair of tracks:

```
playing: track 4 03:41/03:42  ring 100%  underruns 0/0/0
playing: track 5 00:00/04:25  ring 100%  underruns 0/0/0
```

### Reset cause is now reported, after a wrong guess about it

Both M5 logs show the banner printing, `disc: spinning up...`, and then the
board booting again from scratch. I read that as the board restarting itself at
the drive's first spin-up -- peak current draw for the whole system -- and
inferred a brown-out on the shared rail.

**It was the reset button.** There was no fault and no supply problem; the
pattern in the log was somebody pressing reset between flashes, which looks
exactly the same from the console as a brown-out does. The guess was built
on nothing but the ordering of two lines.

Which is the argument for the change made anyway: `POWMAN_CHIP_RESET` carries
sticky status bits for the last reset, and the RP2350 could have been asked
instead of inferred. `media_reset_cause()` in `board_init.c` decodes them --
`HAD_BOR` (brown-out detector), `HAD_GLITCH_DETECT` (supply glitch),
`HAD_RUN_LOW` (the reset pin), `HAD_POR` (power-on), plus the watchdog and
debugger causes -- and `media_stdio_early()` prints it as the first line of
every target, before the banner:

```
reset     : RUN pin pulled low (reset button)  (CHIP_RESET 00040000)
```

A brown-out, a watchdog timeout, a debugger reset and a finger on the button
are all identical from the console and have nothing in common as fixes. Now
none of them has to be guessed at.

**The M2 startup reset remains unexplained**, and is still on the open
questions list. It is a separate event from these, it has not been seen since,
and if it recurs the boot line will name it.

### Noted for M7: the console echoes into the status line

Typing during playback interleaves with the periodic status line:

```
pplaying: track 4 00:27/03:42  ring 100%  underruns 0/0/0
auseplaying: track 4 00:29/03:42  ring 100%  underruns 0/0/0
```

That is "pause" being typed one character at a time between two status lines.
Harmless, and `mon` turns the status line off, but the UI milestone should
either hold the line while a command is being typed or redraw the prompt
after it.

### M5 acceptance: met

| Criterion | Status |
|---|---|
| A disc plays from the ring through I2S | **met** -- 4:24 and 4:40 runs, `underruns 0/0/0` |
| No audible glitches | **met**, including two track boundaries |
| `play` from the console | **met**, with and without a track argument |
| `pause` from the console | **met**, position held, no pop on resume |
| `stop` from the console | **met** |
| `next` from the console | **met** |
| `prev` from the console | **met**, both the restart and the step-back case |

All seven criteria met on hardware. M5 closed.

## M6 -- buffering policy

Status: **built, not yet run on hardware.**

Acceptance (section 8): "Watermarks work, and the drive idles while the buffer
drains. Gapless transitions between tracks. A short drive stall does not cause
an underrun."

Gapless transitions were already met in M5, twice, on two different pairs of
tracks -- not by anything written for it but because playback is a span and
nothing happens at a boundary. So M6 is the other three things.

### The measurement M6 exists to fix

M5's report, for a 4:24 span:

```
  drive         19422 commands, 0 retries, 0 short, 0 silenced
```

19,422 commands for 23,299 sectors is **1.20 sectors per command** against a
configured chunk of 16, issued at 72.6 per second for the whole span.

`cd_read_plan_chunk()` was doing exactly what it was asked. It answers "how
many sectors may I read", bounded by free space in the ring -- and once the
ring is full it stays full, with the consumer freeing one sector every 13.3
ms. So the honest answer is 1, and M5 issued it, forever, in lockstep with
playback. The buffer was full the entire time and bought nothing.

### Two changes

**The producer consults the watermarks.** `cd_ring_policy_next()` was written
and host-tested back in M0 and never called by anything. Now the producer asks
it every loop:

```c
cd_read_state_t want =
    cd_ring_policy_next(fill_state, cd_ring_level(), cd_ring_usable(),
                        water_low_pct, water_high_pct);
```

With the section 5 defaults of 50% and 95% on a 3499-sector ring, that is
1749..3324 sectors, or 23.3..44.3 seconds of audio. The drive fills to 44 s,
stops, and does not read again until 23 s is left.

**A chunk the planner allows is not necessarily one worth issuing.** That
second question is now `cd_read_chunk_worth_issuing()` in `cd_read.c` --
pure, host-tested, and the reason the chunk size means anything at all:

```c
if (n >= max_chunk) return true;   /* a whole chunk */
return n >= remaining;             /* or all that is left */
```

A fragment is only right when the span is ending, or when the caller has
deliberately dropped the preference to 1 to isolate a bad sector. The
hysteresis makes the fragment case rare on its own, since filling now starts
with 1749 slots free, so this is mostly a guard -- but it is the rule that
makes the failure impossible rather than unlikely.

Both changes together, predicted:

| | M5 measured | M6 predicted |
|---|---|---|
| sectors per command | 1.20 | 16 |
| commands for the 47:52 disc | ~180,000 | ~13,500 |
| drive duty cycle | 100% | ~17% |
| idle stretches | none | 21 s at a time, ~137 bursts |

The 4.3 s refill burst assumes the 852 kB/s M3 measured. The duty cycle is
what section 8 means by "the drive idles while the buffer drains", and it is
also the first time the 8 MiB of PSRAM does anything for power rather than
just for skip resistance.

### Proving the anti-skip, rather than asserting it

"A short drive stall does not cause an underrun" is trivially true with 23
seconds of headroom -- but trivially true is not measured, and the
alternative is shaking the drive and hoping.

`stall <seconds>` stops submitting reads for a set time while playback
continues. It is accounted for exactly like an idle drive, because that is
what it simulates: one that is not delivering. The ring drains visibly on the
status line, and the question is whether `underruns` stays at 0 and whether
the buffer recovers afterwards.

A stall longer than 44 seconds *should* underrun, and that is worth doing too
-- a buffer whose limit cannot be found has not been characterised.

### New console commands

| | |
|---|---|
| `water <lo> <hi>` | set the watermarks, % of the ring. Rejects `lo >= hi`, which is what makes it hysteresis rather than a single threshold the level chatters across |
| `stall <seconds>` | stop reading for a while, playback continuing |

The status line now says what the drive is doing:

```
playing: track 4 00:29/03:42  ring 99%  drive idle  underruns 0/0/0
```

and the report carries the duty cycle:

```
  drive         1456 commands for 23299 sectors (16.0 per command)
  duty cycle    reading 41.2 s of 267.4 s (15%) in 6 bursts
  watermarks    fill below 50%, stop at 95% of 3499 sectors (1749..3324)
```

Host suite: **164,616 checks, all passing** (cd_read gains 21).

### What hardware has to settle

The watermarks introduce something no previous milestone had: **long stretches
where the drive is sent no commands at all.** Twenty-one seconds of silence on
the bus, repeatedly, is new, and there are two ways it could bite:

- The drive may spin down on its own and need to spin up again for each burst,
  making refills much slower than the predicted 4.3 s. There is 23 s of
  headroom, so this should be absorbed rather than audible -- but it would
  show in the duty cycle and in the burst count.
- TinyUSB's own state, and the `msc_host.c` race from M3, have only ever been
  exercised with a command in flight most of the time.

| Check | Expected |
|---|---|
| `play` then watch | `drive read` to 95%, then `drive idle` for ~21 s, repeating |
| the report | about 16.0 sectors per command, duty cycle well under 30% |
| sustained listen | `underruns 0/0/0` throughout, no change in sound |
| `stall 30` | ring drains ~40% to ~10%, `underruns 0/0/0`, then refills |
| `stall 60` | expected to underrun -- finding the limit is the point |
| `water 20 90` | a longer idle stretch and a bigger burst, still no underruns |
| a track boundary | still gapless, now with a refill burst possibly across it |

### First hardware run: the drive idles, and the limit is where it should be

The alternation works, and the numbers are tighter than the predictions.

**Steady state.** Sampling the 2 s status line:

| Phase | Observed | Meaning |
|---|---|---|
| idle drain | 93% at 01:23 -> 50% at 01:43 | 1505 sectors in 20 s = **75.2 sectors/s** |
| refill | 50% at 01:43 -> 92% at 01:49 | ~5 s burst, ~440 sectors/s delivered |

The drain rate is the first thing worth stopping on. 75.2 sectors/s against a
CD's exact 75.0 is not a coincidence and not a calibration -- the ring is being
emptied by the I2S clock and nothing else, so measuring the drain measures the
clock. The refill runs at roughly 1 MB/s, which is about 5.5x real time and
faster than M5's 852 kB/s, because 16-sector commands are what the drive is
good at.

So the cycle is about 20 s idle and 5 s reading: **a duty cycle near 20%**,
against the 17% predicted. The drive is idle four fifths of the time.

### `stall 30`: comfortable

```
stall: no reads for 30 s; ring is 84% (2954 sectors, 39 s of audio)
playing: track 1 00:43/04:11  ring 80%  drive STALL  underruns 0/0/0
...
playing: track 1 01:11/04:11  ring 20%  drive STALL  underruns 0/0/0
stall: 30000 ms over, reads resume with ring at 20% (704 sectors)
```

84% to 20% is 2239 sectors in 30 s: 74.6 sectors/s, the same real-time drain.
Thirty seconds with the drive sent nothing at all, `underruns 0/0/0`
throughout, 9.4 s of audio still in hand at the end.

### `stall 60`: the limit, and it arrives exactly where the arithmetic says

This is the one that was supposed to fail, and the way it failed is worth more
than the pass.

```
stall: no reads for 60 s; ring is 82% (2887 sectors, 38 s of audio)
playing: track 1 02:49/04:11  ring  3%  drive STALL  underruns 0/0/0
playing: track 1 02:50/04:11  ring  0%  drive STALL  underruns 13/13/0
playing: track 1 02:50/04:11  ring  0%  drive STALL  underruns 163/163/0
playing: track 1 02:50/04:11  ring  0%  drive STALL  underruns 313/313/0
```

Four separate things to read out of that.

**The underrun count is a clock.** The counter steps by exactly 150 every
status line. 150 half-buffers x 588 frames = 88,200 frames per 2 s =
**44,100 frames/s.** While the ring was empty and every buffer was being
filled with substituted silence, the I2S path was still clocking out at
precisely the nominal sample rate. `late 0` the whole way through: the DMA
never missed a deadline. The failure mode is not degradation, it is silence
delivered on time.

**The totals close.** 1600 underruns x 588 frames = 940,800 frames = **21.33 s
of inserted silence.** The stall was 60 s and the buffer held 38.5 s, so
21.5 s of silence was due. Measured 21.33 s. The buffer level, the drain rate,
the stall length and the underrun count are four independent measurements and
they agree to within two tenths of a second.

**The position froze at 02:50 and stayed there** for the whole 21 s. That is
the documented behaviour rather than a bug: position is `span_start +
ring.popped`, so it is the position in the *data*. During an underrun the
consumer pops nothing while the clock runs on, and the display lags by exactly
the silence inserted. Asserted in M5, observed in M6.

**The drive came back in about a second.** Reads resumed with the ring at 0%
and 1513 underruns; by the next line the ring was at 8% and the count had
stopped at 1600. Those 87 extra underruns are 87 x 588 / 44100 = **1.16 s**
from the resume to the first sector landing, after sixty seconds of a silent
bus. That retires the spin-down risk flagged above: whether the drive stayed
spinning or restarted, 1.16 s against 23 s of headroom at the low watermark is
not a threat. There was a 8% -> 6% dip on the next line as the consumer briefly
outran the refill, then it climbed monotonically and never ran dry again --
from empty, with no preroll.

### What the anti-skip figure actually is, measured

| Buffer state | Audio held | Survivable interruption |
|---|---|---|
| high watermark (95%) | 44.3 s | ~44 s |
| low watermark (50%) | 23.3 s | ~23 s |
| full (3499 sectors) | 46.6 s | -- |

The second row is the honest number, because in steady state the low watermark
is the worst case: it is the least the buffer ever holds. Section 5 of the
proposal predicted "roughly 23 s left" at 50%; the drain measurement confirms
it to three significant figures.

A tolerance of 23 s of total read failure is in a different class from a
Discman's few seconds.

### The report, over a clean six-minute span

```
--- playback report (on request) ---
  played        05:56 of audio (26715 sectors)
  elapsed       357.254 s
  ring          pushed 29040, drops 0, underruns 0
  i2s           15753696 frames out (357.250 s), starved 0, late 0
  drive         1815 commands for 29040 sectors (16.0 per command)
                0 retries, 0 short, 0 silenced
  duty cycle    reading 69.0 s of 357.2 s (19%) in 14 bursts
  watermarks    fill below 50%, stop at 95% of 3499 sectors (1749..3324)
  epx           1 conflicts, 0 stale avail
  no underruns.
```

**16.0 per command is not a rounding.** 1815 x 16 = 29040 exactly: every
command in six minutes was a full sixteen sectors, no fragments at all. That
is `cd_read_chunk_worth_issuing()` doing its whole job -- a span that does not
end inside the window never produces a partial chunk, so the configured chunk
size now means what it says.

| | M5 | M6 | |
|---|---|---|---|
| sectors per command | 1.20 | **16.0** | 13.3x |
| commands per second | 72.6 | **5.08** | 14.3x fewer |
| commands for a whole disc | ~180,000 | **13,464** | |
| duty cycle | 100% | **19%** | |

The predictions from before the run were a 4.3 s burst, 21.0 s idle, 17% duty
and 13,465 commands for the disc. Measured: 4.93 s burst, 20.6 s idle, 19%
duty, 13,464 commands by arithmetic. The one that was off is the burst, and in
the useful direction -- the bursts deliver **990 kB/s, 5.6x real time**, so a
refill of the whole watermark band takes five seconds.

Two details in the report are worth naming because they look like
discrepancies and are not:

- **pushed 29040 against played 26715.** The difference, 2325 sectors, is what
  was still in the ring when the report was taken -- 66% of it, and the next
  status line said 64%. The producer is supposed to be 2000-odd sectors ahead;
  that gap *is* the buffer.
- **357.250 s of I2S against 356.2 s of popped sectors.** The 1.03 s of
  difference is the preroll: `transport_play()` captures the frame count, then
  150 sectors are buffered while core 1 clocks out explicit silence. It is not
  an underrun and is not counted as one, which is exactly why pause and preroll
  write silence and return true rather than failing the callback.

Across the run: 29,040 sectors, 68.3 MB, **zero retries, zero short
transfers, zero silenced sectors, zero underruns.** The one `epx` conflict is
the known `msc_host.c` race from M3, once per insertion, unchanged.

### The track boundary, incidentally

The span was started at track 2 and the status line at the end of the run read
`track 3 01:24/05:38`. Checking it: 18837 + 26715 = 45552, which is 6285
sectors past track 3's start at 39267 -- 83.8 s, or 01:24. **The run crossed
the track 2 -> 3 boundary** with `underruns 0/0/0`.

Worth being precise about what that does and does not prove. Whether one of
the fourteen refill bursts happened to straddle the boundary is not knowable
from this output, and it does not matter: `cd_player_span()` resolved the whole
thing to one contiguous LBA range before the first read was issued, so the
producer has no boundary logic to get wrong. There is no code path that cares.
The gapless transitions are a property of the span abstraction, not of
anything that runs at the boundary.

### M6 acceptance

| Check | State |
|---|---|
| `play` then watch | **met** -- 20.6 s idle, 4.93 s read, repeating |
| the report | **met** -- 16.0 sectors per command, 19% duty cycle |
| sustained listen | **met** -- 5:56, `underruns 0/0/0`, no change in sound |
| `stall 30` | **met** -- 0 underruns, 9.4 s margin left |
| `stall 60` | **met** -- underran at the predicted second, recovered in 1.16 s |
| a track boundary | **met** -- track 2 -> 3, 0 underruns |
| `water 20 90` | not run -- a tuning sweep, not an acceptance criterion |

M6 is met. `water 20 90` is left as a demonstration of the tradeoff rather
than a requirement: a 20/90 band is 2449 sectors, so about 33 s of drain and a
7 s burst, at the cost of dropping the steady-state safety margin from 23 s to
9 s. The console can show that whenever it is interesting.

## M7 -- UI

Acceptance: *"The OLED shows track number, elapsed time, and buffer fill. The
console has a `help` command."* The console half has been there since M3, so
this milestone is the display, plus the console cleanups M5 and M6 wrote down
and did not act on.

The panel is an SSD1306, 128x32, 0.91", on I2C1 at SDA GPIO2 / SCL GPIO3
(proposal section 3, connector J9).

### Three files, split along the line the constraints draw

| File | SDK? | What it is |
|---|---|---|
| `ssd1306_fb.c` | no | framebuffer, 5x7 font, drawing, dirty tracking |
| `ui.c` | no | the layout: a status struct in, a framebuffer out |
| `ssd1306.c` | yes | I2C1, address probe, page writes |

The reason the layout is pure, and not merely a nice-to-have: **everything
that goes wrong with a 0.91" display goes wrong in the layout.** A string one
character too long, a right-aligned field that runs off the panel, a two-digit
track number overlapping the elapsed time. None of that is visible in a serial
log, and all of it is miserable to find by squinting at a 22 mm screen.

So `ui_render()` takes a plain struct and fills a framebuffer, with no I2C and
no clock anywhere in it, and the host tests print the result as ASCII art.
The layout was reviewed -- and two problems in it found -- before the panel
was wired up at all. The same art is available on the running firmware through
a new `screen` command, which works **even with nothing plugged into J9**,
because rendering is not gated on a panel having answered.

### The dirty-page design, and the bug in my first version of it

A full 128x32 frame is 512 bytes, which over I2C at 400 kHz is 11.5 ms. The
display lives on core 0 next to TinyUSB and the ring producer. M6 says that is
harmless -- 19% drive duty cycle, refills at 5.6x real time -- but it is an
avoidable stall in the loop that feeds a DAC, so the framebuffer tracks which
of its four pages have actually changed and the driver sends at most one page
(128 bytes, 2.9 ms) per main-loop iteration.

My first version maintained the dirty mask in the write path: every store
compared the byte it was about to write with the byte already there and set
the page's bit only on a real change. That is the obvious design and it does
not work, which the host test caught immediately:

```
  FAIL test_ui.c:279: fb.dirty == 0 (15 vs 0)
```

`ui_render()` clears the framebuffer and redraws it from scratch. So every
inked page is blanked by the clear -- a change -- and re-inked by the draw --
another change. The mask reads "all four pages dirty" on every render no
matter what moved on screen. The optimisation would have done nothing at all
while looking like it worked, and on hardware it would have shown up only as
11.5 ms of I2C every refresh instead of 6 ms a second.

The fix was to **derive** the mask instead of maintaining it. The framebuffer
now carries a second copy of itself:

```c
typedef struct {
    uint8_t data[SSD1306_FB_BYTES]; /* what should be on screen */
    uint8_t sent[SSD1306_FB_BYTES]; /* what the panel was last given */
    uint8_t force; /* bit p: resend page p even if it compares equal */
} ssd1306_fb_t;
```

A page is dirty when the two differ. The write path got simpler -- it just
writes -- and the mask cannot drift from the contents, because it is a
comparison rather than a latch. It also means undoing a change makes the page
clean again without the driver doing anything, which is exactly the property
that lets the renderer stay stateless.

The cost is 512 bytes of SRAM. The result is that a steady second of playback
changes only the elapsed-time digits, which live in two pages: about 6 ms of
I2C per second, and a screen that has not changed costs nothing at all.

`force` exists for one specific case: a freshly zeroed framebuffer compares
equal to its own shadow, so without it the driver would never send anything
after init, and the panel would stay blank forever.

### The layout

```
 y  0..13   elapsed time, scale 2        |  y  0..6   "TRK  3"   right
                                         |  y  8..14  "OF 05:38" right
 y 17..23   phase word, left             |            drive state / underruns, right
 y 25..31   buffer bar, full width
```

Rendered by the host tests, at the worst case of every field at once -- track
99 of 99, 99:59, a five-digit underrun count, a full buffer:

```
|..######......######................##########....######.....................................#####.####..#...#........###...###.|
|##......##..##......##....####......##..........##......##.....................................#...#...#.#.#.........#...#.#...#|
|..########....########......................##....########.....................................#...#...#.#...#........##....##..|
|........##..........##....####..............##..........##........................###..#####........###...###........#####..###.|
|..####........####....................######......####...........................#...#.#..............#.....#...##...#...#....#.|
|####..#......###..#...#..###..#...#..###.......................................................#....###...###...###...###...###.|
|#.....#####.#...#...#....###..#...#..####......................................................#....##....##....##....##....##..|
|################################################################################################################################|
```

Decisions worth recording:

- **One layout for all four transport states.** Stopped, buffering, playing
  and paused draw the same fields in the same places. A display that
  rearranges itself as the transport changes is harder to read than one that
  does not, and the track count and buffer level are worth seeing while
  stopped.
- **No track, no time: a different screen.** No drive, no disc, reading the
  TOC and a data-only disc each get a centred headline and a subtitle, because
  there is nothing to put in the track and time fields and a big legible
  message is the whole point.
- **Underruns displace the drive state.** An underrun is the one thing on this
  screen worth interrupting for, so it takes the field. The count is clamped
  to five digits so the `!` cannot be pushed off the panel.
- **The bar keeps its outline when empty**, so an empty buffer reads as "empty"
  rather than as a display that has died.

### Two findings from the host tests

**Alignment is by glyph cell, not by ink.** The first right-alignment test
asserted that the last lit pixel of a right-aligned field lands on the last
column of the panel. It failed: `'1'` has a blank fifth column, so `"TRK 11"`
stops one pixel short while `"TRK 18"` reaches the edge. The test was wrong,
not the code -- aligning ink instead of cells would move the field sideways as
the digits changed, which is the kind of flicker that looks like a loose
connection. Cell alignment is now the documented contract and the test asserts
the property that matters: equal-length strings land on the same grid whatever
their glyphs.

**`SSD1306_H` was both the panel height and an include guard.** `#define
SSD1306_H 32` in `ssd1306_fb.h` and `#ifndef SSD1306_H` in `ssd1306.h`. The
compiler said so immediately. Renamed to `SSD1306_WIDTH`/`SSD1306_HEIGHT`,
which is clearer anyway.

### The two register values that make a 0.91" panel work

```c
0xA8, 0x1F   /* multiplex ratio = 32 rows   (0x3F would be 64) */
0xDA, 0x02   /* COM pin configuration       (0x12 would be 64-row) */
```

These are the usual reason a 128x32 module shows a doubled, interlaced-looking
image, and what makes them a trap is that the wrong values still produce a
*picture* -- so it reads as a layout bug rather than a configuration one. Both
are named constants with the alternative written next to them.

Also: `0xAF` (display on) is deliberately **not** in the init list. The panel's
RAM contents at power-up are undefined, so turning it on before writing
anything shows a frame of noise. `ssd1306_init()` configures, blanks all 512
bytes, and only then turns the display on.

### The display is optional, and that is a requirement

J9 is a header. The panel can be absent, miswired, or pulled off by a Dupont
lead mid-playback, and none of that may take down a player holding 23 s of
audio and feeding a DAC from the other core. So:

- every transfer has a timeout -- without a module fitted there are no bus
  pull-ups at all, and a floating or shorted bus must not block;
- eight consecutive failures disable the display and say so once, rather than
  spending milliseconds per frame failing forever;
- `ssd1306_init()` returning false is a normal outcome. The banner says what
  it found and the firmware carries on.

Both 0x3C and 0x3D are probed, and the banner reports every address that
answered. That settles **proposal open item 1** empirically: J9 and the M1
OLED footprint share I2C1, so two answers means both are fitted.

### The console echo, fixed where it mattered

M5 logged output like `pplaying:` and `auseplaying:` -- the echo of a typed
`pause` interleaved with the 2-second status line. Anything printed from a
task now goes through `ASYNC_PRINTF`, which erases the prompt and the partial
input, prints, and puts them back.

That also required clearing `line_len` *before* `run_line()` rather than
after, so that an async print reached from inside a command does not redraw a
line the user has already submitted.

**What it does not cover:** `disc.c` prints its own messages (`disc: spinning
up...`, media changes) and is shared with three other firmwares, so those can
still land mid-input. They are event-driven and happen a few times per disc
insertion rather than every two seconds, which is why this was not worth
reaching into shared code for.

### Host tests

| Suite | Checks |
|---|---|
| `ssd1306_fb` | 371 |
| `ui` | 950 |
| `cd_player` | 187 (was 173: `cd_player_audio_count`) |

`cd_player_audio_count()` is new because the count of audio tracks is not the
last audio track's number -- a data track anywhere but the end makes them
differ, and a display showing "TRACK 3 OF 2" is reporting one as the other.

Run `./test_ui -v` to print every screen as ASCII art.

Total: **166,009 checks, all passing.** `play.uf2` is 125,952 bytes, up from
114,176; all six targets build with zero warnings.

### What hardware has to settle

| Check | Expected |
|---|---|
| boot with the panel on J9 | `oled      : SSD1306 128x32 at 0x3c on I2C1 (SDA GPIO2, SCL GPIO3)` |
| boot with J9 empty | `oled      : none found ...; running without a display`, then normal playback |
| the panel at rest | `NO DRIVE` or `NO DISC`, centred and legible |
| `screen` | 32 rows of ASCII matching what the panel shows |
| `play` then watch | elapsed time ticking, bar filling, `TRK n OF m` correct |
| a track boundary | the track number and length change, the time restarts |
| `pause` | `PAUSED` on the panel, time and bar frozen |
| sustained playback | `underruns 0/0/0` -- the display must not cost an underrun |
| typing while playing | the status line no longer splits the echo |
| pull J9 out mid-playback | audio continues; after 8 failures the panel is given up on |

The last two rows are the ones worth the trouble. The display adds I2C traffic
to the core that services USB, and the whole claim of this milestone is that
it is free: if `stats` after a few minutes with the panel running shows
anything other than `no underruns.`, the one-page-per-iteration policy is not
enough and the next step is to move the panel onto DMA.

### First hardware result: the panel works

Reported from the board: the display is working. That settles the parts of M7
that could only fail visibly, and they are the ones that were most likely to:

- the **128x32 register values** are right. `0xA8 0x1F` and `0xDA 0x02` were
  the single biggest risk in this milestone, because the 64-row values produce
  a picture rather than nothing -- a doubled, interlaced image that reads as a
  layout bug. A legible screen means the panel is configured for the panel
  that is actually fitted.
- the **memory layout** is right. `data[page * 128 + x]`, bit `y & 7`, with
  horizontal addressing: get this wrong and the screen is sliced into
  eight-row bands. Asserted in `test_layout_is_page_major()`, now confirmed
  against real hardware.
- the **address probe** found the panel, so I2C1 at 400 kHz works with the
  module's own pull-ups on J9.
- the **dirty-page policy** delivers a readable, updating screen. If `force`
  had been missing the panel would have stayed blank forever; if the mask were
  still being maintained in the write path it would work but cost 11.5 ms a
  refresh, which is not visible by looking at it.

What is still outstanding is the measurement, not the appearance:

| Check | State |
|---|---|
| panel configured and legible | **met** |
| `screen` matches the panel | not yet |
| elapsed time, track, bar all correct | partly -- "seems to work" |
| `underruns 0/0/0` with the panel running | **not yet, and this is the one that matters** |
| J9 empty -> runs without a display | not yet |
| pull J9 mid-playback -> audio continues | not yet |

The underrun check is the whole claim of the milestone. The display adds I2C
traffic to the core that services USB and feeds the ring, and the argument
that it is free rests on two numbers -- one 2.9 ms page per main-loop
iteration, about 6 ms of I2C per second in steady state -- neither of which
has been measured on hardware. A `stats` after a few minutes of playback with
the panel running either confirms it or sends the panel onto DMA.

### The measurement: the display is free

```
--- playback report (on request) ---
  played        02:08 of audio (9635 sectors)
  elapsed       129.411 s
  ring          pushed 11744, drops 0, underruns 0
  i2s           5706540 frames out (129.408 s), starved 0, late 0
  drive         734 commands for 11744 sectors (16.0 per command)
                0 retries, 0 short, 0 silenced
  duty cycle    reading 28.4 s of 129.4 s (22%) in 5 bursts
  no underruns.
```

`no underruns.` with the panel updating five times a second. `starved 0`,
`late 0`, `drops 0`. And 734 x 16 = 11744 exactly, so M6's fragment rule is
untouched: every command still a full chunk.

**The duty cycle needs reading carefully, because the obvious reading is
wrong.** It went from 19% in M6 to 22% here, which looks like the display
costing three points of the drive's time. It is not. The opening burst fills
the ring from empty to the 95% watermark -- 3324 sectors, 8.0 seconds -- and
that is a fixed cost paid once per `play`, amortised over however long the run
lasts. This run was 129 s, M6's was 357 s:

| | M6, no display | M7, display on |
|---|---|---|
| sectors per command | 16.0 | **16.0** |
| burst throughput | 990 kB/s (5.61x) | 973 kB/s (5.51x) |
| cycle period | 25.5 s | 25.9 s |
| opening fill | 7.9 s = 2.2% of the run | 8.0 s = **6.2% of the run** |
| reported duty cycle | 19% | 22% |
| **steady-state duty, opening burst excluded** | **17.5%** | **16.8%** |

Steady-state duty is *lower* with the display running than without it, by
seven tenths of a point -- which is to say the difference is noise and the
display costs nothing measurable. The 19% to 22% gap is almost entirely the
preroll appearing in a run less than half as long.

Burst throughput is down 1.8%, which is the only figure that moves at all and
is within the spread of two runs on different parts of a disc. The cycle
period is unchanged at 25.5 vs 25.9 s.

The preroll silence shows up again, consistently: 5706540 I2S frames against
9635 x 588 = 5665380 popped, a difference of 0.93 s, against M6's 1.03 s.

So the argument the design rested on holds, measured rather than asserted: one
2.9 ms page per main-loop iteration, with the expensive half of the display
spread across iterations and the mask derived so that an unchanged screen
sends nothing, is invisible to a core that is also servicing USB and filling
the ring. The panel does not need to go onto DMA.

### M7 acceptance: met

| Check | State |
|---|---|
| OLED shows track number | **met** |
| OLED shows elapsed time | **met** |
| OLED shows buffer fill | **met** |
| console has `help` | **met** (since M3) |
| panel configured and legible | **met** |
| `underruns 0/0/0` with the panel running | **met** -- and duty cycle unchanged |
| console echo no longer splits the status line | **met** |

Three things built in M7 are still unverified, all of them about the display
being absent rather than present:

- `screen` matching the panel side by side. The layout is confirmed by the
  host tests and the panel is confirmed legible; comparing the two would
  confirm the phase mapping, which is the one part of the chain only hardware
  can check.
- booting with J9 empty.
- pulling J9 out mid-playback, which should give up on the panel after eight
  consecutive I2C failures and leave audio running.

The last two are unplug tests, so they belong with M8's drive-unplug work
rather than being done twice.

## M8 -- robustness

Acceptance: *"Survives disc eject, drive unplug and replug, an unreadable
sector, and an empty drive without a reset or a hang."*

### Decided before starting: `msc_host.c` stays unvendored

The plan carried into M8 was to vendor `msc_host.c` and bound its unbounded
`TUR -> REQUEST SENSE` loop. Checking what that actually unblocks found that
it unblocks nothing -- the `tuh_umount_cb()` claim it rested on was wrong (see
above) -- so the decision is to leave it alone.

The rule, now written into `external/tinyusb_epx/README.md` next to the one
file this project does vendor:

> **Vendor when there is no way to route around the problem from your own
> code. Work around when there is.**

The host port had to be vendored: a 64 kB/s ceiling set by endpoint
allocation is below anything the application can reach, and without the patch
the ring can only drain. `msc_host.c` does not, because
`tuh_msc_scsi_command()` needs only `p_msc->configured` and the drive can be
discovered by trying it -- thirty lines in `disc.c` against two hundred lines
of vendored file, a third hash to keep current, and a re-apply on every SDK
bump. The purchase would be one `epx 1 conflicts` counter reading 0 instead
of 1.

If that retry loop ever produces a real failure rather than a counter, this
is the decision to revisit.

### So M8 starts by measuring, not building

The M2 polling design was built to be order-independent and to work with no
disc, which means three of M8's four requirements may already be met by code
that has been running since M2 and has simply never been tested for it:

| Requirement | Expected to already work, because | Tested? |
|---|---|---|
| empty drive, no hang | the poll never waits for a mount callback | no |
| disc eject | UNIT ATTENTION 0x06/0x28/0x00 -> `CD_MEDIA_CHANGED`, TOC invalidated | no |
| drive unplug and replug | `tuh_umount_cb()` clears `drive_daddr`; `play.c` calls `transport_stop("drive gone")` | no |
| an unreadable sector | **nothing** -- this path has never run | no |

The first three are a code reading, not a measurement, and a code reading is
exactly what was wrong about `tuh_umount_cb()`. Finding out how much of M8 is
already done is the first job.

The fourth is different in kind. M3's retry, sector-isolation and
silence-substitution paths have reported `0 retries, 0 short, 0 silenced`
across roughly 60,000 sectors of real playback. That is good news about the
drive and no news at all about that code. A deliberately marked disc is the
only honest way to exercise it.

### Tests 2 and 3 pass: eject and unplug both recover

```
disc: sense 02/3a/02  NOT READY -> tray open
disc: removed (tray open)
disc: cached TOC discarded
usb: device detached at address 1
usb: drive gone; waiting for another
usb: drive responding at address 1
disc: sense 00/00/00  NO SENSE -> ready
disc: present and ready
```

Eject while stopped is detected through sense 02/3a/02 and invalidates the
cached TOC. Unplug clears `drive_daddr` from `tuh_umount_cb()` -- which is the
callback the old comment said would never fire -- and replug is found by the
poll at the same address, reads a fresh TOC, and plays. Media change is
detected separately through UNIT ATTENTION 06/28/00, and the four
`disc: spinning up...` lines show the 2 s rate limit working.

Two of M8's four requirements, confirmed rather than reasoned about.

### Test 4 fails, and it is the real thing: a timed-out transfer wedges EPX

Ejecting the disc mid-playback does not exercise the silence-substitution
path. It exposes something considerably worse.

```
disc: application command timed out after 5000 ms; abandoning it
play: chunk of 16 at LBA 2464 failed (CSW 255); isolating
playing: track 1 00:13/04:11  ring 42%  drive read  underruns 0/0/0
...
playing: track 1 00:32/04:11  ring 0%  drive read  underruns 2264/2264/0

--- playback report (stop command) ---
  ring          pushed 2464, drops 0, underruns 2345
  drive         155 commands for 2464 sectors (15.8 per command)
                1 retries, 0 short, 0 silenced
  duty cycle    reading 65.1 s of 65.1 s (100%) in 1 bursts
  epx           2066606 conflicts, 0 stale avail
  UNDERRUNS: 2345 ring, 2345 starved, 0 late.
```

**`epx 2066606 conflicts`.** The vendored HCD's contention counter, which
`external/tinyusb_epx/README.md` says "should always read zero", read two
million -- about 46,000 refusals a second for the 45 seconds the wedge lasted.
It is the counter that identifies the whole failure, and the reason it exists
is that the M3 patch made EPX a shared resource.

The chain:

1. The disc leaves mid-read, so the drive never completes the bulk IN data
   phase of a READ CD.
2. `disc.c`'s 5 s timeout fires. It clears `in_flight`, calls the app
   callback with a 255 sentinel, and prints "abandoning it".
3. **But the transfer is still live on EPX, and on this port it cannot be
   cancelled.** `hcd_edpt_abort_xfer()` in `hcd_rp2040_epx.c` is
   `// TODO not implemented yet`, returning false -- a stub we inherited from
   upstream and never touched, because nothing had ever needed it.
4. EPX is one shared register set across control and every bulk endpoint. It
   is now permanently occupied by a transfer that will never complete, so
   *every* subsequent transfer is refused. The drive cannot be commanded
   again, by anyone, until reset.
5. `chunk_done(ok=false, 255)` takes the `in_flight_sectors > 1` branch:
   isolate, `stat_retries++`. That single increment is the `1 retries`.
6. The next `submit_next_chunk()` drops to one sector, decides it is worth
   issuing, and `disc_submit()` fails on EPX contention -- so it **returns
   early without touching `sector_attempts`**.
7. `sector_attempts` therefore never reaches `CD_READ_MAX_RETRIES`, the
   silence substitution never runs, and the producer spins.

So M8's acceptance -- "without a reset or a hang" -- fails here. It is a hang
that keeps printing.

Everything else in the report is consistent with that reading, which is what
makes it trustworthy:

- 154 commands x 16 = 2464 sectors delivered, and `stat_cmds` is 155. The one
  failed command is exactly the gap between 15.8 and 16.0 per command.
- the ring drained 46% to 0% in about 20 s, which at 46.65 s for a full ring
  is the usual real-time drain.
- 2345 underruns x 588 frames = 31.3 s of inserted silence; elapsed 65.1 s
  minus 32.85 s of audio played minus the 0.93 s preroll leaves 31.3 s.
- `late 0` throughout. Once again the I2S path kept exact time with nothing
  to play.

### Three defects, separable

**A. A timed-out transfer is never cancelled, and on this port cannot be.**
The severe one, and not specific to a disc eject: *any* command timeout from
any cause wedges the USB path until reset. The fix is to implement
`hcd_edpt_abort_xfer()` -- `USB_SIE_CTRL_STOP_TRANS_BITS` exists for exactly
this and is self-clearing -- then clear the endpoint's buffer control and
`active` flag and hand EPX back, and have `disc.c` call
`tuh_edpt_abort_xfer()` from its timeout path.

Worth noting what this does *not* require: the file is
`external/tinyusb_epx/hcd_rp2040_epx.c`, which this project already vendors
and already maintains. The decision recorded above not to vendor a third file
is unaffected -- the work lands in a file that is already ours.

**B. `submit_next_chunk()`'s failure path is unbounded and bypasses the retry
counter.** The silence substitution is only reachable through `chunk_done`,
so only a command that was actually *issued* can ever be retried or given up
on. A command that cannot be issued is invisible to the retry policy. Even
with a working abort, a drive that refuses commands would spin rather than
degrade. This needs its own bound and its own path to silence.

**C. The status line lies while this happens.** `drive read` and
`duty cycle 100% in 1 bursts` while nothing can be read at all. `fill_state`
tracks what the policy wants, not what the drive is doing; a submit that
keeps failing should show as something other than reading.

B and C are both in `play.c` and both cheap. A is the milestone.

### The fix: a give-up policy, and a time bound on the spin

Four changes, one of them pure.

**1. `cd_read_failure_action()`, in `cd_read.c` and host-tested.** The policy
that was missing:

```c
if (sector_attempts < CD_READ_MAX_RETRIES)                  return CD_READ_RETRY;
if (max_consecutive_bad && consecutive_bad >= max_consecutive_bad)
                                                            return CD_READ_GIVE_UP;
return CD_READ_SUBSTITUTE;
```

`CD_READ_MAX_CONSECUTIVE_BAD` is 75 -- exactly one second of audio -- and
`badmax <n>` changes it, 0 meaning no limit. The right value is unknown until
a damaged disc says how long a real defect runs, so it is measurable rather
than asserted, like `chunk`, `water` and `stall` before it.

The reason this constant has to exist: **the per-sector policy cannot tell a
scratch from a missing disc.** Both fail every read, and "retry three times,
substitute silence, move on" is correct for the first and catastrophic for the
second -- it would carry a disc that is not there all the way to the lead-out,
forty minutes of silence. One sector at a time they are identical. What
separates them is the run length.

**2. Giving up does not stop playback.** The ring may hold 44 s of audio that
read perfectly, and the disc being gone says nothing about those sectors. So
`producer_give_up()` sets `producer_done` -- the state the end of a span
already uses -- and the consumer plays the buffer out and ends through the
normal path, naming the cause:

```
play: disc unreadable; playing out the 3324 sectors already buffered (44 s)
...44 seconds of music...
play: buffer played out
--- playback report (disc unreadable) ---
```

Discarding a buffer that is already paid for would be a worse failure than the
one being reported, and this is what an anti-skip buffer is *for*.

**3. The submit bound is time, not count.** This is the part that needed
care. `disc_submit()` refusing is normally transient, and the loop runs tens
of thousands of times a second -- M8 measured 46,000 refusals a second -- so
three strikes would be spent in 65 microseconds by ordinary contention and
substitute silence for sectors that read perfectly. Counts work per sector,
where attempts are paced by real transfers; on a path that spins they are
meaningless. So: nothing accepted for 2 s while the policy wants to read means
the stack is wedged, not busy, and it gives up with the diagnosis attached.

**4. Polling in the idle gaps, so an eject is seen as an eject.**
`transport_play()` switched polling off wholesale, which is why nothing
detected the ejected disc -- during playback there was no channel to detect it
through. M6 leaves the bus silent four fifths of the time, so a TUR in those
gaps costs nothing and names the cause properly (`disc removed` rather than
`disc unreadable`). Reading still owns the bus during a burst.

Also: `drive_str()` now reports `BLOCKED` rather than `read` when submits are
being refused, since the status line spent 45 s claiming the drive was reading
while nothing could be read; and the report prints the EPX conflict holder and
wanted endpoints, which is the line that would have given M8's diagnosis
outright instead of after a hunt.

### A bug introduced and caught in review, not on hardware

The first version of change 4 was one line:

```c
disc_set_polling(fill_state != CD_READ_FILLING);
```

in `play_task()`. `disc_set_polling(true)` resets the poll deadline to now, so
that resuming polls promptly rather than waiting out a stale one -- which
means calling it every iteration resets the deadline faster than
`POLL_INTERVAL_MS` can ever elapse. TURs would have gone out back to back for
the entire idle gap.

That would have filled the twenty seconds of silence M6 exists to create,
while the duty-cycle counter -- which only measures READ bursts -- carried on
reporting 19%. A measurement that had stopped being true. Now gated on a
change, with `disc_polling()` as the source of truth so the two other callers
cannot desynchronise it.

### Host tests

`cd_read` gains `test_failure_action()`, which sweeps the policy
exhaustively: every attempt count below the retry limit, the exact
substitute/give-up boundary, a cap of 0 and a cap of 1, and a monotonicity
check across every cap from 0 to 8 -- because a policy that oscillated between
substituting and giving up would be unpredictable on a disc that is marginal
rather than broken.

| Suite | Checks |
|---|---|
| `cd_read` | 673 (was 454) |

Total: **166,170 checks, all passing.** `play.uf2` is 131,072 bytes.

### What hardware has to settle

| Check | Expected |
|---|---|
| eject while playing | `disc removed`, ~44 s of music plays out, then `buffer played out` |
| the report after that | `silenced` small, `worst run` small, a named stop reason |
| `badmax 0` then eject | silence substituted to the lead-out: the old behaviour, on request |
| a scratched disc | retries and silenced non-zero, playback continues, `underruns 0` |
| **duty cycle, unchanged** | **~19% and ~25 s cycles: the idle-gap TURs must not fill the silence** |
| unplug mid-playback | unchanged from test 3 -- immediate stop, drive gone |
| after a wedge, replug | `hcd_device_close()` clears EPX, so the drive should work again |

The duty-cycle row is the one that matters most, because it is the one that
can regress silently. The last row is worth checking because it determines
whether `hcd_edpt_abort_xfer()` still needs writing: if a replug recovers,
the wedge is survivable without a reset, which is what M8's criterion asks.

## M8 hardware: eject while playing, after the fix

36 minutes of continuous playback from track 1, then the tray button at
`track 9 00:45`.

```
play: disc removed; playing out the 2809 sectors already buffered (37 s)
... 37 s of music, ring draining 80% -> 2% ...
play: buffer played out
play: stopped (disc removed)

--- playback report (disc removed) ---
  played        35:58 of audio (161872 sectors)
  elapsed       2159.405 s
  ring          pushed 161872, drops 0, underruns 0
  i2s           95223660 frames out (2159.413 s), starved 0, late 0
  drive         10117 commands for 161872 sectors (16.0 per command)
                0 retries, 0 short, 0 silenced (worst run 0), 0 submits refused
  duty cycle    reading 381.2 s of 2159.4 s (17%) in 83 bursts
  epx           1 conflicts, 0 stale avail
                first conflict: held by ep 81, wanted by ep 02
  no underruns.
```

The defect is gone: 2345 underruns became 0, and the stop is named rather
than being a spin that had to be ended by hand.

### What the numbers say

**The duty cycle did not regress.** 17% in 83 bursts, where M6 measured 19% in
14 -- and the drop is the right direction for the right reason, since M6's 19%
was a 6-minute run carrying its opening fill, which a 36-minute run amortises
away. 2159.4 s / 83 = **26.0 s per cycle** against 25.6 s predicted from the
watermarks (1575 sectors of drain at 75/s, plus 4.6 s of fill). So the
idle-gap TURs are not filling the silence -- the row that mattered most,
because it is the one that could have regressed without saying so.

**Every command was full-size.** 10117 x 16 = 161,872 exactly, so not one
chunk was fragmented or retried across 36 minutes. 10,117 commands where M5's
rate would have needed roughly 135,000.

**The fill rate is consistent with M6.** 1919 sectors per burst (1575 of
drain plus the 4.6 s the consumer keeps taking) in 4.59 s is 983 kB/s, against
the ~990 kB/s measured in M6.

**fs, a third time.** 95,223,660 frames in 2159.413 s is 44,096.4 Hz, within
1 ppm of the 44,097.2 Hz the clock arithmetic predicts, over a span long
enough that it is no longer a rounding artefact.

**Eight track boundaries, gaplessly.** Tracks 1 through 9 with `underruns
0/0/0` throughout and no boundary visible in the ring trace, which is what the
span abstraction is supposed to buy: there is no code at a boundary to get
wrong.

This also retires M4's 10-minute criterion with something much stronger than
the tone it asked for, and with numbers attached, which the earlier full-disc
play did not have.

### What this test did NOT exercise

The last status line before the eject reads `drive idle`. The disc left during
an idle gap, so no bulk read was outstanding, the TUR found the tray open, and
the clean path took it from there. `0 submits refused` proves it: the submit
watchdog never fired, and neither did the consecutive-bad limit.

So of the four changes, only change 4 (idle-gap polling plus the media check)
was tested. **The EPX wedge path is still unverified.** At a 17% duty cycle an
eject lands in a read burst about one time in six, so the way to reach it is
to eject immediately after a `drive read` line appears. What should happen
then is the 5 s command timeout, submits refused for 2 s, and
`usb stack not accepting commands` -- reaching the same clean stop by the
other road.

### A regression the test exposed, and the fix

During the 37-second play-out every status line read `track 0 00:00/00:00`.

`disc_toc()` returns NULL the instant the tray opens, and all four position
readouts -- the monitor line, `status`, `pause` and the OLED -- derived track,
offset and length from it. So the readout blanked at precisely the moment the
anti-skip buffer was doing the thing it exists to do.

The fix is to give the span its own copy of the TOC, taken when the span is
resolved and dropped when it ends:

```c
static cd_toc_t span_toc;
static bool     span_toc_valid;

static const cd_toc_t *pos_toc(void) {
    return span_toc_valid ? &span_toc : disc_toc();
}
```

~1.6 kB, and it cannot go stale within a span: the sectors in the ring came
from that disc, so that is the TOC which describes them. It also keeps
working across a track boundary during the play-out, which a cached
current-track triple could not -- with no TOC there is no way to know the
boundary went past.

Transport commands keep using `disc_toc()`. Starting or skipping needs a disc
that is actually in the drive, and `transport_skip()` already refuses on
`!disc_has_toc()`, which is the correct answer while playing out a disc that
has gone.

## M8 hardware: the EPX wedge path, by the other road

Second attempt, timed to land in a read burst. The last status line before the
eject reads `drive read`, which is the case the first test missed.

```
playing: track 2 00:37/04:32  ring 71%  drive read  underruns 0/0/0
disc: application command timed out after 5000 ms; abandoning it
play: chunk of 16 at LBA 24117 failed (CSW 255); isolating
playing: track 2 00:39/04:32  ring 67%  drive BLOCKED  underruns 0/0/0
play: no command accepted for 2000 ms after 76220 refusals;
      epx held by ep 81, wanted by ep 02
play: usb stack not accepting commands; playing out the 2213 sectors
      already buffered (29 s)
... 29 s of music, ring 67% -> 2%, underruns 0/0/0 throughout ...
play: buffer played out
play: stopped (usb stack not accepting commands)

--- playback report (usb stack not accepting commands) ---
  played        01:10 of audio (5280 sectors)
  ring          pushed 5280, drops 0, underruns 0
  i2s           3148740 frames out (71.404 s), starved 0, late 0
  drive         331 commands for 5280 sectors (15.9 per command)
                1 retries, 0 short, 0 silenced (worst run 0), 76220 submits refused
  epx           76281 conflicts, 0 stale avail
  no underruns.
```

This is the exact sequence that produced 2,345 underruns and a hang that had
to be ended by hand. It now ends in 7 seconds of detection and 29 seconds of
music, with **zero underruns** -- the ring never starved, because the producer
was stopped rather than left spinning against a dead bus.

### 76,220 refusals is the number that justifies the design

38,110 per second. A count-based bound of three strikes, which is what "retry
a couple of times and then move on" would mean literally, would have been
exhausted in **79 microseconds** -- long before the 5-second SCSI timeout had
even reported the failed command, and while the ordinary transient contention
the code legitimately expects was still in progress. It would have substituted
silence for sectors that were about to read perfectly.

The time bound is the only kind of bound that means anything on a path that
can be retried 38,000 times a second.

### `0 silenced (worst run 0)` is also the right answer

Submit failures deliberately do not advance `sector_attempts`. That was defect
C in the original diagnosis -- the reason the spin never terminated -- but it
is correct behaviour in itself: a command that was never sent tells you
nothing about the sector. Not one sector was falsely written off as unreadable
during 76,220 failures, and the span ended for the true reason instead.

### Why no `disc: removed` appeared this time

Once EPX is wedged, nothing reaches the bus -- including the TEST UNIT READY
that would have reported the open tray. The arithmetic confirms it: 76,281
conflicts less 76,220 refused submits less the 1 at startup leaves 60, and the
play-out ran about 30 s at `POLL_INTERVAL_MS` 500 ms. Those 60 are disc.c's
own polls, resumed when the producer gave up, and refused every one.

So the two roads out of a mid-read eject are genuinely different mechanisms,
not two views of one:

| Eject lands in | Detected by | Reported as |
|---|---|---|
| an idle gap (~83% of the time) | the TUR poll finding the tray open | `disc removed` |
| a read burst (~17%) | the submit watchdog, bus wedged | `usb stack not accepting commands` |

The first test exercised only the top row, which is why the second was worth
timing deliberately. Both now end at the same place: the buffer is played out
and the stop is named.

### What this leaves

`hcd_edpt_abort_xfer()` is still a stub, and the wedge is still a wedge --
the fix makes it survivable, not absent. Whether it needs writing comes down
to one question that has not been asked yet: **does a replug clear it?**
`hcd_device_close()` zeroes `*ep->buffer_control`, calls
`hw_endpoint_reset_transfer()` and hands EPX back, so it should. If it does,
the stub is a robustness improvement rather than an M8 requirement.

## M8: the wedge persists, and what three more `play` attempts showed

Three `play` commands after the wedge, with the drive still plugged in:

```
> play 3
play: track 3, LBA 39267..215435 (39:08 of audio to the end of the span)
buffering: track 3 00:00/05:38  ring 0%  drive BLOCKED  underruns 0/0/0
play: no command accepted for 2000 ms after 77721 refusals;
      epx held by ep 81, wanted by ep 02
play: usb stack not accepting commands; ...
play: stopped (usb stack not accepting commands)
  elapsed       2.045 s
```

Two useful facts and one defect.

**The watchdog is idempotent, and the firmware stays usable.** Each attempt
costs 2.045 s and ends with the reason named. Before the fix the first attempt
would have spun until power-cycled; now the wedge is a condition you can
interrogate by asking, as many times as you like. That matters more than it
sounds: a failure you can re-provoke on demand is one you can diagnose.

**The EPX counter is a lifetime total, and it adds up.** 154,248 ->
231,970 -> 309,713 across the three reports, and 309,713 - 231,970 = 77,743
against that span's 77,725 refusals plus a few polls. So nothing is being
lost or double-counted; the bus really is refusing every single attempt.

### The defect: a span that produced nothing reported an underrun

Two of the three attempts ended `UNDERRUNS: 1 ring, 1 starved`. The span never
received a single sector, so there was no underrun to have -- blaming the span
for failing to feed audio it never had is just wrong.

The cause is in pre-roll:

```c
if (state == ST_PREROLL &&
    (cd_ring_level() >= PREROLL_SECTORS || producer_done)) {
```

The `producer_done` disjunct is there for a legitimate case -- a span short
enough to be buffered in full before pre-roll completes, which should start at
once rather than wait for a cushion it will never reach. But `producer_done`
with an *empty* ring is not a short span. It is a span that got nothing. The
code announced `buffered 0 sectors, starting`, enabled the output, and the
end-of-span test silenced it again an iteration later; core 1 only had to get
one pop into that window to record a starve.

The window is a few milliseconds, which is why it was 2 of 3 rather than 3 of
3 -- and why reasoning about the odds is the wrong response. The guard removes
the window:

```c
if (state == ST_PREROLL && cd_ring_level() > 0 &&
    (cd_ring_level() >= PREROLL_SECTORS || producer_done)) {
```

That needed one consequence handled: a span with nothing in it now stays in
pre-roll, so the end-of-span test has to fire there too, or it would sit
buffering a ring that nothing is ever going to fill.

```c
if (producer_done && cd_ring_level() == 0 &&
    (state == ST_PLAYING || state == ST_PREROLL)) {
```

The messages were tidied to match, since "playing out the 0 sectors already
buffered (0 s)" followed by "buffer played out" described a play-out that
never happened. A give-up with an empty ring now says `nothing buffered to
play out`, and the pre-roll exit prints nothing of its own -- the give-up has
already given the reason and `transport_stop()` repeats it.

### Still unanswered

The drive was never unplugged, so whether a replug clears EPX remains the open
question, and with it whether `hcd_edpt_abort_xfer()` needs writing.

## L/R channel ordering: the test that can actually detect a swap

Nothing in this project has ever proved that the left channel of a disc comes
out of the left ear. The reason is in the tone filler:

```c
out[i * CD_WORDS_PER_FRAME]      = s; /* left */
out[i * CD_WORDS_PER_FRAME + 1u] = s; /* right */
```

The two words are bit-identical. A swap is therefore undetectable -- by ear,
on a scope, in a capture -- and M4's `run 600` could not have caught one. The
header comment even claimed identical channels "makes a swapped or dead
channel obvious", which is half right: a dead channel, yes; a swapped one,
never.

A desk read of `i2s.pio` against the PCM5102A's one-bit delay would only show
what the PIO *intends*. It cannot see the LRCLK phase as the DAC latches it,
and it cannot see the wiring between the DAC and whatever you are listening
on. The whole path is the thing under test, so the test has to drive one
channel at a time.

`cd_tone_fill_i2s_ch()` takes a channel mask and fills the unselected channel
with digital silence. The phase still advances once per frame whatever the
mask, so muting a channel does not detune the one that is left -- a property
the host test asserts, along with the one that stops the test passing
vacuously: a selected channel must actually carry signal somewhere in the
block, or a filler that wrote silence everywhere would satisfy the
word-by-word comparison perfectly.

`cd_tone_fill_i2s()` is now a wrapper on `CD_TONE_CH_BOTH`, so every existing
caller and test is unchanged.

In `i2s_test`: `chan <left|right|both>`.

That change also exposed a latent bug in the console parser. `word_is()` did
not skip leading whitespace, while `next_u32()` did -- so a command with a
keyword argument rather than a numeric one could never have worked: after
`chan`, the cursor sits on the space before `left`. No existing command took
a second keyword, so nothing had tripped over it.

### The test -- built, deliberately not run

| Step | Expected |
|---|---|
| `chan left` | tone in the **left** ear only |
| `chan right` | tone in the **right** ear only |

If they are the other way round, the swap is real and the fix is in the PIO
word order or the LRCLK phase. If one is silent, that is a wiring or DAC
fault, not an ordering one.

**Skipped by decision, 2026-12-08.** The command is in the firmware and the
host tests cover the filler, so this costs two console commands whenever it is
wanted. Until then the project's position on channel ordering is honest but
unchanged: **unproven, not verified.** Nothing downstream depends on it, and a
swap would be inaudible on most material, which is exactly why it is worth
knowing that nobody has checked.

## M8: recovering the wedge from our own code

The wedge survived the span. Three `play` commands after it each refused in
2.045 s, and only a physical replug cleared it -- which confirmed where the
problem lives, since nothing about the drive or the disc had changed.

Giving up ends the *span*. It does nothing about the *controller*, and those
are different objects.

### The route taken, and why

| Option | Cost |
|---|---|
| implement `hcd_edpt_abort_xfer()` | a change to the vendored HCD |
| `tuh_deinit(0)` then `tuh_init(0)` | a re-enumeration, about a second |

`external/tinyusb_epx/README.md` already decided this: *work around when you
can, vendor when you cannot.* The restart needs no change to the vendored file
at all, and it is a software replug in a precise sense -- `tuh_deinit()` calls
`process_removing_device()`, which fires the `tuh_umount_cb()` disc.c already
handles, and `hcd_init()` sets `epx_owner = &epx`. The physical replug having
worked is direct evidence that this teardown is sufficient.

The abort's only advantage is keeping a span alive through a transient stall
with the disc still in the drive, and that has never once been observed. Every
wedge so far was caused by the disc leaving, which ends the span regardless.
So the abort would buy a case that may not exist, at the price of more
divergence in the file we are trying to keep thin. It stays a stub, and the
reasoning is recorded so a future transient stall can reopen it.

### Two decisions inside the implementation

**The request comes from play.c, not from disc.c's timeout.** A timeout alone
is not evidence of a wedge -- a slow command can time out with the controller
perfectly healthy, and tearing down the stack for that would be a cure far
worse than the disease. The evidence is "nothing accepted for 2 s while the
policy wants to read", and `play.c`'s submit watchdog is the only code that
knows it. `disc_request_restart()` takes the reason as a string so the log
says which caller asked.

**It is deferred, not immediate.** `tuh_deinit()` destroys the queue and mutex
that `tuh_task()` stands on, and the request arrives from inside a completion
callback. So it sets a flag, and `disc_task()` acts on it at the top of the
next iteration, before `tuh_task()`.

`disc_restarts()` is in the playback report when non-zero. Expected to be 0:
any other number means the controller wedged and was recovered, which is
exactly the kind of thing that should not be invisible.

### What hardware has to settle

| Check | Expected |
|---|---|
| eject during a read burst | 5 s timeout, `usb: restarting the host stack (bulk endpoint wedged)` |
| then, without touching anything | the drive re-enumerates by itself, `usb: drive responding at address N` |
| close the tray, `play` | a fresh TOC and playback, with no replug |
| the report afterwards | `1 host stack restart(s)` |
| a normal eject while idle | **no restart at all** -- the TUR path still handles it, and a restart there would be a regression |

The last row is the one to watch. The restart is for a wedged controller, not
for a missing disc, and the common case must not reach it.

## M8 hardware: the idle-eject path on the current build

Eject at `track 1 00:17` with the drive idle, then the tray closed again
during the play-out.

### The position readout fix works

```
play: disc removed; playing out the 2847 sectors already buffered (37 s)
playing: track 1 00:19/04:34  ring 77%  drive idle  underruns 0/0/0
...
playing: track 1 00:53/04:34  ring 4%   drive idle  underruns 0/0/0
play: buffer played out
```

`track 1 00:19` through `00:53`, where this run previously showed
`track 0 00:00/00:00` for the whole 37 seconds. The span's own TOC copy
carries the position after `disc_toc()` has gone.

### The restart did not fire, which is the result that mattered

`0 submits refused`, no `usb: restarting the host stack` line. The idle eject
was caught by the TUR poll and handled by the clean path, exactly as before
the restart existed. The sledgehammer stayed in the cupboard, which was the
one row flagged as a possible regression.

Report: 4128 sectors, 258 commands x 16 exactly, **0 underruns**, 20% duty,
`epx 1 conflicts` (the usual one at startup).

### An unplanned result that is better than the test asked for

The tray was closed while the buffer was still draining, and the drive spun
up, reported `UNIT ATTENTION -> medium changed`, and **re-read the whole TOC
while playback continued** -- ten tracks of READ TOC traffic, concurrent with
the consumer draining the ring, and `underruns 0` throughout. Nothing was
designed for that case; it falls out of the producer being done and the
consumer not caring where its sectors came from.

It also exercised `pos_toc()` in its interesting state: a *valid* `disc_toc()`
alongside a live `span_toc`. The display kept using the span's copy, which is
correct -- the sectors in the ring came from the disc that was ejected. The
same disc went back in here so the two agree, but had it been a different one
the readout would still have described the audio actually playing.

### The four detach messages are the power problem, not a bug

```
usb: device detached at address 1
usb: device detached at address 1
usb: device detached at address 1
usb: device detached at address 1
reset     : power-on  (CHIP_RESET 00010000)
```

Note what is *absent*: no `usb: drive gone; waiting for another`, and no
`usb: device attached` either. That line is gated on
`ev->daddr == drive_daddr`, so `drive_daddr` was 0 every time -- the device
reached SET ADDRESS (which is what sets `dev->connected` and so fires
`tuh_umount_cb`) and never got as far as the MSC mount.

Four failed enumerations followed by a power-on reset is the signature of
section 9's known hardware issue: the drive pulls over 1 A at spin-up on a
bodged supply with no series element. The firmware reported each partial
enumeration honestly and never claimed a drive it did not have, which is the
`drive_daddr` guard doing its job.

### M8 against its criterion

> Survives disc eject, drive unplug and replug, an unreadable sector, and an
> empty drive without a reset or a hang

| Requirement | State |
|---|---|
| disc eject | **met**, by both roads: TUR poll when idle, submit watchdog when mid-read |
| drive unplug and replug | **met** |
| empty drive | **met** |
| an unreadable sector | **not met** -- needs a deliberately damaged disc |

Still unverified on this build: the restart itself, which needs an eject timed
into a read burst.

### Worth considering, not built

The disc was back and ready about 15 seconds before the buffer ran out, and
the span could have simply resumed -- same disc, same LBAs, the producer
cursor still where it stopped. A tray bump would become a non-event rather
than something you have to restart by hand, which is about as Discman-like as
this project gets.

The identity check it needs is already paid for: compare the returning TOC
against `span_toc` and resume only if they are identical. That is a pure
comparison of two structs the project already owns, host-testable, and
strictly safer than trusting `medium changed` not to mean a different disc.

## M8 hardware: the restart clears the wedge

Eject timed into a read burst, on the build with the restart.

```
playing: track 3 00:15/04:05  ring 67%  drive BLOCKED  underruns 0/0/0
play: no command accepted for 2000 ms after 84968 refusals;
      epx held by ep 81, wanted by ep 02
play: usb stack not accepting commands; playing out the 2328 sectors (31 s)
usb: restarting the host stack (bulk endpoint wedged)
usb: host restarted; waiting for the drive to re-enumerate
...
usb: drive responding at address 1
disc: sense 02/3a/02  NOT READY -> tray open
```

**It works.** The drive re-enumerated by itself, reported the open tray through
the normal sense path, and was ready to use again -- no replug, no reset. The
report says `usb 1 host stack restart(s) to clear a wedge` and
`epx 0 conflicts`, the latter because `hcd_init()` zeroes the counter, which is
itself confirmation that the controller was re-initialised rather than nursed.

That settles the last design question: **`hcd_edpt_abort_xfer()` does not need
writing.** The wedge is recoverable from our own code, the vendored HCD is
unchanged, and the stub's reasoning is recorded if a transient stall ever
turns up to justify it.

### But the recovery ate the play-out

```
play: usb stack not accepting commands; playing out the 2328 sectors (31 s)
usb: device detached at address 1
usb: drive gone; waiting for another
play: stopped (drive gone)
  played 00:15 of audio (1162 sectors)
  ring   pushed 3488
```

3488 pushed, 1162 played. **2326 good sectors -- 31 seconds of music -- were
discarded one line after the firmware promised to play them.**

The cause is in `play_task()`:

```c
if (!disc_present()) {
    transport_stop("drive gone");
    return;
}
```

`tuh_deinit()` calls `process_removing_device()`, so the restart's teardown is
a detach, indistinguishable from a real one. The watchdog gave up, asked for
the restart, and the restart destroyed what the give-up had just saved.

This was always wrong, not only in combination with the restart: the sectors
in the ring are in RAM and have nothing further to do with the drive. So a
detach is now a give-up:

```c
if (!disc_present()) {
    producer_give_up("drive gone", now);
}
```

Every way of losing the disc or the drive -- tray open, endpoint wedged, cable
pulled, stack restarted -- now does the same thing: the producer stops, the
consumer finishes what is buffered, and the span ends through the one path
with the cause named. The self-inflicted detach needs no special case, which
is better than teaching this code to recognise its own footprints.

**This changes a recorded result.** M8's test 3 noted a physical unplug as an
immediate stop. Up to 44 s of music now plays on after the cable is pulled.
That is the anti-skip buffer doing precisely what it exists for; throwing away
audio already paid for was the stranger behaviour, and it only looked
reasonable because nothing had yet made the cost visible.

### M8 against its criterion

| Requirement | State |
|---|---|
| disc eject | **met**, both roads |
| drive unplug and replug | **met** |
| empty drive | **met** |
| a wedged controller, no reset | **met** -- recovers itself |
| an unreadable sector | **not met** -- needs a damaged disc |

One criterion left, and it needs a disc nobody minds losing.

## M8 acceptance

> Survives disc eject, drive unplug and replug, an unreadable sector, and an
> empty drive without a reset or a hang

| Requirement | Verdict | Evidence |
|---|---|---|
| disc eject, idle gap | met | TUR finds the tray open, 37 s plays out, `disc removed`, 0 underruns |
| disc eject, mid-read | met | 5 s timeout, 84,968 refused submits, watchdog at 2 s, play-out, named stop |
| drive unplug | met | producer gives up, the buffer plays out, `drive gone` |
| replug | met | re-enumerates at the same address, fresh TOC, plays |
| wedged controller | met | restarts the host stack from our own code; drive returns unaided, `epx 0 conflicts` |
| empty drive | met | `NO DISC`, and `play` refuses with a reason |
| an unreadable sector | **not met** | needs a deliberately damaged disc |
| no reset, no hang | met | nothing in M8 required a power cycle once the fixes were in |

**Waived by decision, 2026-12-08.** The unreadable-sector criterion is the
only one outstanding and it cannot be met without physically ruining a disc.
What stands in for it is weaker and worth naming as such: the policy it would
exercise -- `cd_read_failure_action()` -- is swept exhaustively on the host,
every attempt count below the retry limit, the substitute/give-up boundary,
caps of 0 and 1, and monotonicity across every cap from 0 to 8. That proves
the decision table, not the drive's behaviour on a real defect. The number
most likely to be wrong is `CD_READ_MAX_CONSECUTIVE_BAD`, which is why it is
`badmax` on the console rather than a constant.

### What M8 changed, in one view

Four defects, all found by hardware and none by inspection:

| Defect | Fix |
|---|---|
| a lost disc spun forever substituting silence | `cd_read_failure_action()` and a run-length limit |
| a wedged endpoint refused submits 38,000 times a second | a **time**-bounded watchdog, because a count bound dies in 79 us |
| the position readout blanked during a play-out | the span owns a copy of the TOC |
| a span that got nothing reported an underrun | pre-roll will not start on an empty ring |

And two behaviours that are now uniform rather than three special cases: every
way of losing the disc or the drive stops the *producer* and lets the consumer
finish, and every one of them names its cause in the report.

The one thing M8 did not need: `hcd_edpt_abort_xfer()`. It is still the
upstream stub. The wedge is recoverable without it, so the vendored HCD stays
as thin as it was.

## Milestones are complete

M0 through M8 are done, two with a criterion waived (M4 superseded by a harder
soak, M8 short of a damaged disc). What follows is the stretch list from
section 8 of the proposal, starting with CD-Text.

## CD-Text, step one: find out whether the disc has any

The first stretch goal. No new CDB code was needed -- `CD_TOC_FORMAT_CD_TEXT`
and a format argument to `cd_cdb_read_toc()` have been there since M1 -- so
`cdtext` is one command that issues READ TOC/PMA/ATIP format 5 and shows what
comes back.

Deliberately not a parser. Not every disc carries CD-Text, and if this one
does not then pack reassembly, CRC checking and multi-block string handling
would have had nothing to run on. The question comes before the work.

The reply is a 4-byte header -- a big-endian length, then two reserved bytes --
followed by an integral number of 18-byte packs. The length excludes its own
two bytes, so the payload is `len - 2` and the pack count is that over 18.

The probe prints one line per pack: type, track reference, sequence, block
byte, and the 12 payload bytes with NUL shown as `.` and non-printables as
`?`. Those 12 bytes are **not** a string -- a pack can hold the tail of one
title, a NUL, and the start of the next -- so showing the shape is more
honest than printing them as text and inviting the wrong conclusion. Pack
0x80 is a title, 0x81 a performer, and **track reference 0 means
album-level**, so a disc title and a track title differ only in that byte.

### Two things recorded now so the parser does not have to rediscover them

The probe cheats on the allocation length, using a fixed 2048 bytes. A real
implementation must read it in two steps: ask for 4 bytes, take the length,
then ask for exactly that. The spec allows 3,640 packs = 65,520 bytes, which
clears the 65,535-byte ceiling by **fifteen bytes** -- and above that ceiling
`msc_host.c` truncates silently rather than failing, the same trap documented
at the top of `cd_read.h`. A probe can cheat because a disc with more than
2 kB of CD-Text still answers the question being asked.

Second: the display is 21 characters wide (128 px, 5x7 plus spacing) and
titles run to 160. So scroll or truncate, and since `ui.c` is pure, scroll
position is a function of time and string length that can be host-tested like
everything else there.

### The test

With a disc loaded and playback stopped: `cdtext`.

| Result | Meaning |
|---|---|
| `no CD-Text on this disc` | this disc has none; try another before building a parser |
| `N packs` and a list | it is there, and the pack types say what is worth showing |
| `command failed (CSW ...)` | the drive does not support format 5 at all |

The third outcome is the one that would end the feature rather than redirect
it, and it is worth knowing which of the three applies before any parsing code
exists.

## CD-Text: the disc has it, and the probe was wrong

`cd-info` on the same disc in the same ASUS SBC-06D2X-U, with LSNs matching
our TOC exactly (0, 18837, 39267 ... 215435):

```
Language 0 'English':
CD-TEXT for Disc:
        TITLE: Reise, Reise
        PERFORMER: RAMMSTEIN
CD-TEXT for Track  1:
        TITLE: Reise, Reise
...
CD-TEXT for Track 11:
        TITLE: Amour
```

So the data is there, the drive can read it, and the three-way question the
probe was built to answer has a fourth answer: **our command was wrong.**

### The answer was in the repository, written during M1

`disc.c`, four lines above the TOC reader:

```c
/* READ TOC is a two-step read: the 4-byte header carries the length of the
 * whole response, so ask for the header first rather than guessing a size.
 * Requesting more than the drive wants to send makes some drives stall the
 * data phase instead of short-transferring it. */
```

The probe asked for a flat 2048 bytes. This drive stalled the data phase,
nothing completed, the 5 s timeout fired, and the abandoned transfer left EPX
wedged. Every symptom in the log follows from that one line having been
ignored, on the same command family, on the same drive, with the warning
already in the file -- and the write-up even restated the two-step rule as
something "a real implementation must do", while shipping a probe that did
not.

The probe is now two steps: ask for `CD_TOC_HEADER_BYTES`, take the
big-endian length, ask for exactly `len + 2`. Chaining the second command
from the first's completion is explicitly supported -- disc.c clears the
command slot before calling out, with a comment saying why.

### The wedge happened from the console, and nothing was watching

This is the more serious finding. The submit watchdog lives in `play.c` and
only runs during playback, so a command issued from the console wedged the
controller with no recovery path at all. The restart worked perfectly in M8
and would never have fired here.

The signal belongs in disc.c, where every command goes through one function:

```c
static bool wedge_suspect;   /* a command was abandoned; EPX may still hold it */
```

Set when a command is abandoned on a timeout, cleared whenever anything
completes, and `scsi_issue()` asks for a restart when a submit is refused
while it is set.

The two halves are each insufficient and together conclusive. A timeout alone
is not enough, because the data can still arrive at 5.1 s and complete
normally -- the late completion clears the suspicion, which is the case the
flag exists to avoid acting on. A refused submit alone is not enough either;
that is ordinary contention, 38,000 times a second during a read burst. But
*abandoned a command, then the stack would not take another* admits no benign
reading.

That it is not a guess matters: `hcd_edpt_abort_xfer()` is a stub, so
abandoning a command cancels our bookkeeping and nothing else. The transfer
is still live on the shared register set by construction.

`play.c`'s watchdog stays, because it answers a different question -- whether
to give up on this *span* and play out the buffer -- which only arises during
playback. disc.c now owns the controller's health, which is where it belongs.

### Also confirmed in the same log

The pre-roll guard works. A `play` against the inherited wedge reported
`nothing buffered to play out`, `played 00:00`, and **`no underruns`** where
two of three attempts previously invented one.

And the restart closed the loop unaided, which it had not been seen to do
before:

```
usb: restarting the host stack (bulk endpoint wedged)
usb: device detached at address 1
usb: device attached at address 1
usb: drive responding at address 1
disc: present and ready
--- disc: 11 tracks ---
```

Detach, attach, enumerate, TOC, and `play 1` worked. No human action at any
point.

## CD-Text decoded, and what the capture proved

The two-step read works. 418 bytes, 23 packs, and the numbers are exact:

| | bytes | packs |
|---|---|---|
| 12 title items (disc + 11 tracks), NUL-terminated | 120 | 10 |
| 12 performer items | 120 | 10 |
| SIZE_INFO | 36 | 3 |
| | **276** | **23** |

23 x 18 = 414, plus the 4-byte header = **418**, which is what the drive
returned. The 4-byte-header-plus-18-byte-pack model is now arithmetic, not an
assumption.

### The trap, visible in one line of the capture

```
pack 2:  80 TITLE  trk 1  seq 2  blk 0b  |e.Mein Teil.|
```

The leading `e` finishes track 1's `Reise, Reise`; then `Mein Teil` is
track 2's -- in a pack whose ID2 says **1**. Text items for a pack type form
one NUL-separated stream that runs straight through pack boundaries, and ID2
names only where a pack *starts*. A decoder that attributed a pack's text to
its ID2 would mislabel almost every title on this disc.

`blk 0b` confirms the other half: block 0, character position 11, and `e` is
indeed index 11 of a twelve-character title. The character position is
redundant for a forward parse, so the decoder tracks the item boundary itself
and keeps ID2 for resynchronising.

### SIZE_INFO, read without a hex dump

The three 0x8f packs printed as `.??.??......`, `.......??...`,
`....?.......`, with `.` for NUL and `?` for non-printable. That is enough to
confirm the whole layout:

| byte | value | meaning |
|---|---|---|
| 0 | 0x00 | character code: ISO 8859-1 / ASCII |
| 1, 2 | 0x01, 0x0b | first and last track: 1 and 11 |
| 3 | 0x00 | copyright |
| 4, 5 | 0x0a, 0x0a | ten title packs, ten performer packs |
| 19 | 0x03 | three size packs |
| 20 | 0x16 | last sequence number: 22 |
| 28 | 0x09 | EBU language code: English |

Every one of those matches the disc, and byte 28 independently reproduces the
`Language 0 'English'` that `cd-info` reported. A printable-shape dump turned
out to carry more than it looked like it did.

### The decoder

`cd_text.c` is pure and host-tested. Design decisions worth keeping:

**One arena, not an array of strings.** 99 tracks x 2 fields x 161 bytes is
31 kB to hold the 228 bytes this disc uses. Items live NUL-terminated in a
1.5 kB arena and are referenced by offset, with **offset 0 reserved as the
empty string** -- so "absent" needs no separate flag and every accessor can
return a usable `const char *` rather than NULL.

**A bad CRC drops the pack, and the count is reported.** A dropped pack
corrupts the stream either side of it, so `bad_crc` non-zero means the text
may be *wrong*, not merely short. The test asserts exactly that: spoiling the
pack holding `Dalai Lama` loses track 3's title entirely and leaves track 4
reading `eine Lust` -- and tracks 5 to 11 intact, because ID2 resynchronises
the stream. Without the resync one bad pack would shift every later title by a
track.

**A zero CRC is accepted.** Some pressings never computed one, and rejecting
them would throw away text that is otherwise perfectly good.

**First writer wins** on each item, because a one-byte item is usually the
0x09 "same as the previous track" convention rather than a real title.

### The tests, and why the fixture is not circular

`test_cd_text.c` builds the packs for this disc with an encoder that computes
ID2 the way a pressing plant does -- the track whose item the pack starts in.
A fixture that set ID2 per pack contents would have hidden the very bug it
exists to catch, so the test asserts the encoder reproduces the captured
pack 2 byte for byte before testing any decoding.

The expected strings are the ones `cd-info` printed, read independently
through the same drive on a PC, so they are not this decoder's own output
written down and called a test.

118 checks. Two of the first six failures were in the fixture, not the code,
and both were worth having: the encoder was not padding its final partial
pack, and the language code is an array indexed **by block**, so a disc whose
text lives in block 1 declares its language at byte 29 rather than 28.

Also fixed: `word_is()` in `play.c` had the same missing whitespace skip that
`i2s_test.c` did, found the moment `cdtext raw` became the first command in
that firmware to take a keyword argument.

### Next

The strings are kept in `disc_text` for the display. 128 px at 5x7 gives 21
characters, and the longest title here is `Stein um Stein` at 14 -- so most of
this disc fits without scrolling, which was not obvious before there was a
real disc to measure.

## CD-Text on hardware, and then on the display

The decode matched `cd-info` byte for byte -- every title, the performer, the
language, the character set -- read from the raw packs on the board against a
reference produced independently on a PC. That is the strongest form the
project's "pure logic, host-tested" rule can take: the same bytes, two
decoders, one answer.

So the probe became a feature.

### Reading moved into disc.c, where the TOC is read

CD-Text is disc metadata that lives in the lead-in, read once per disc and
invalidated with the TOC, which is precisely the TOC's own lifecycle. So it is
now two more ops in disc.c's state machine -- `OP_CDTEXT_HEADER` and
`OP_CDTEXT_FULL`, chained off a successful `READ TOC` -- rather than something
the console asks for. `disc_text()` returns the decoded struct or NULL;
`cdtext` is now only a view of it.

One guard was needed, and it is the kind that is obvious only after M8:

```c
static bool text_unsupported;
```

Reading CD-Text automatically means a drive that answers format 5 by stalling
the data phase would cost a 5-second timeout **and a host-stack restart on
every disc insert** -- turning an optional nicety into a permanent tax on
every disc. One refusal is remembered, and only a drive attaching clears it,
because a different drive may well support what this one does not.

### The title on the panel

128 px at a 6-pixel pitch is 21 characters, and the state row already carried
the phase word on the left and the drive state on the right.

The title replaces **the phase word, and only while playing.** That is the
whole argument: `PLAYING` beside a clock that is visibly counting says
nothing, while `BUFFERING`, `PAUSED`, `NO DISC` and the rest are the only
place that information appears at all. So the title takes space that was being
wasted, and nowhere else.

```
 9:21                TRK  9
                   OF 03:56
Stein um Stein        idle
[##############......]
```

Truncation, not clipping. The right-hand field is placed from the panel edge,
so a long title would be drawn straight through it and leave both unreadable
-- clipping at the panel edge, which the framebuffer does for free, is not
enough. The title is cut to `21 - strlen(right) - 1` characters first.

And the underrun alert still wins the right-hand field, which now also makes
the title shrink: `!99999` is six characters, so the title gets fourteen.

### The tests

`test_ui.c` gained four, and the way they look at the panel matters. Each
compares the *column occupancy of the whole state row band*, y 17 to 23,
rather than one scanline -- because a single row can be blank for every glyph
in a word, which would let an "is the ink the same" assertion pass without
looking at anything.

| Test | What it pins |
|---|---|
| title replaces the phase word | the row changes, starts at x=0, and an empty or NULL title falls back byte for byte |
| only while playing | all seven other phases render identically with and without a title |
| a long title does not overlap | with `BLOCKED` on the right, every column from x=78 is **identical** to the render with no title at all |
| underruns still win | the alert displaces the drive word and the title shrinks to fourteen cells |

The overlap test is the one worth having: it is the failure that would have
looked fine in every short-title case and only shown up on someone else's
disc.

1016 checks in `ui`, 118 in `cd_text`.

## `eject` and `close`

The CDB builder was already there. `cd_cdb_start_stop_unit()` was written
during M1, with spin up, spin down and eject documented and tested, and had
never had a caller. Adding the command meant adding the *caller*, plus the one
combination the builder's comment had not named: `start=true, load_eject=true`
is load, which closes the tray. One builder, four meanings, one bit apart --
which is why they are not four functions.

### IMMED is set, and that is the interesting decision

A tray takes a second or three to move. The obvious implementation waits for
the command to complete, and would be wrong here, because of something M8
built: a command still outstanding at the 5-second timeout now sets disc.c's
`wedge_suspect`, and a refused submit after that **restarts the whole USB host
stack**. A slow tray would look exactly like the failure that recovery exists
for, and an ordinary eject on an unhurried drive would tear down and
re-enumerate the bus.

So IMMED is set and the command returns as soon as the drive accepts it.
Nothing is lost by not waiting, because the result already arrives through
machinery that exists: the `TEST UNIT READY` poll reports `tray open` going
out and `medium changed` coming back, the TOC is discarded and re-read either
side, and CD-Text follows the TOC. The console narrates the whole sequence
without `cmd_tray()` knowing anything about trays.

```
> eject
eject: asking the drive...
eject: accepted; watch for the tray
disc: sense 02/3a/02  NOT READY -> tray open
disc: removed (tray open)
disc: cached TOC discarded
```

### `eject` stops first; the tray button does not

Typing `eject` is an explicit "I am done with this disc", so it stops the
transport and discards the buffer before sending the command. Letting the
ordinary path handle it would open the tray and then keep playing for another
forty seconds out of PSRAM -- which is the right answer for the physical
button, and a strange one for a command somebody just typed.

That asymmetry is deliberate and worth keeping: the two routes mean different
things. A bump or a tray button is an accident to be ridden out; a typed
command is an instruction.

`close` does not stop anything, because there is nothing to stop.

Still unwired from the same builder: spin-down, which is the section 5 idle
policy and the next entry on the stretch list. The drive currently idles with
the disc spinning whenever the buffer is full.

### "eject: no drive" was true and useless

A second drive was plugged in, the console printed `usb: device attached at
address 1`, and `eject` answered `eject: no drive`. Both messages were
correct. They answer different questions.

`disc_present()` is `drive_daddr != 0`, and `drive_daddr` is only set when a
`TEST UNIT READY` has been *successfully submitted* -- which needs TinyUSB's
MSC driver to have claimed the interface. `tuh_mount_cb()` fires earlier, at
the end of enumeration. So between the attach line and the
`usb: drive responding at address N` line there is a window, normally under
the 500 ms poll interval, in which a drive is plainly attached and `eject`
will say there is no drive. The same state can also be permanent, when
`msch_open()` rejects the device for reporting anything other than subclass
0x06 with protocol 0x50.

disc.c knew about the attach and threw it away: `EV_ATTACH` only printed. It
now keeps the address, and `disc_attached_daddr()` returns it *only while no
drive is answering*, so the one caller that cares can tell a human which of
the two states it is in and what to do about each:

```
eject: device at address 1 has not answered as mass storage
       yet. Give it a second and retry; if it never does,
       flash usb_enum.uf2 to see what it reports.
```

usb_enum.uf2 is the right second step because it already prints the verdict
in as many words -- it walks the configuration descriptor and says whether
TinyUSB's MSC host driver will accept or **reject** the device, and why.

The lesson is not about USB. A status predicate that collapses two states
with different remedies is fine for control flow and wrong for a message to
a person, and the attach line printing right above the denial is what made
it obvious.

## A second drive, and the subclass that rejects it

The new drive is a Generic/External, VID:PID `0x13fd:0x0840`, full speed,
self-powered. `usb_enum` named the fault outright:

```
  itf 0 alt 0     : class 0x08 subclass 0x02 protocol 0x50, 2 endpoint(s)
                    mass storage: SFF-8020i / MMC (ATAPI, typical for CD/DVD)
  => TinyUSB's MSC host driver will REJECT this device.
```

`msch_open()` opens with

```c
TU_VERIFY(MSC_SUBCLASS_SCSI == desc_itf->bInterfaceSubClass &&
          MSC_PROTOCOL_BOT  == desc_itf->bInterfaceProtocol);
```

Subclass 0x06 or nothing. This drive declares 0x02, SFF-8020i / MMC, so the
interface is never claimed, `tuh_msc_scsi_command()` always fails, the probe
loop in `poll_tick()` fails silently forever, and `drive_daddr` stays 0. That
is the permanent form of the state the previous commit taught `eject` to
describe -- and the useful outcome of that commit is that it pointed straight
at `usb_enum` rather than at a retry.

Proposal section 6 called this in advance: *"Some report subclass 0x02
(MMC-5). TinyUSB's MSC host may reject 0x02; patch or wrap it if needed."*
Nine milestones later, it does, and it does.

The declaration is the only thing that differs. Subclass 0x02 is the same MMC
command set over the same Bulk-Only Transport; every CDB this project sends
(READ TOC, READ CD, TEST UNIT READY, REQUEST SENSE, START STOP UNIT) is MMC,
which is why `cd-info` talks to both drives without noticing.

### Wrapped, not vendored

`external/tinyusb_epx/README.md` sets the rule -- work around when you can,
vendor when you cannot -- and this one can be worked around. Vendoring
`msc_host.c` would mean carrying 900 lines to change one predicate, a second
MD5 guard, and re-vendoring on every SDK bump.

What makes the wrap possible is that `msch_open()` is referenced exactly once
upstream, in usbh.c's class driver table. So CMake compiles the SDK's
`msc_host.c` with `-Dmsch_open=msch_open_scsi_only`, and compiles usbh.c
without it: the table now resolves to `src/msc_atapi.c`. Confirmed in the
link:

```
10003bb4 T msch_open            <- ours
1000b724 T msch_open_scsi_only  <- the SDK's, renamed
```

Our `msch_open()` passes an unmodified descriptor through for anything that
is not ATAPI-on-BOT, so a 0x06 drive and every USB stick behave exactly as
upstream. For 0x02 and 0x05 it copies the interface descriptor and its
endpoint descriptors, writes 0x06 into the copy, and calls the SDK with that.

**The copy is the part worth keeping.** The descriptor usbh.c hands over
points into the live enumeration buffer, which usbh.c then walks itself to
find where the interface ends. Editing that byte in place would have worked
and would have been a trap: usbh.c parsing a descriptor rewritten underneath
it. A copy leaves the buffer alone.

Two guards, because this is the kind of cleverness that rots quietly:

- CMake counts the `msc_host.c` entries in `tinyusb_host_base` and fails the
  configure if it is not exactly one. Zero means the rename silently did
  nothing and `msch_open` is defined twice; two means something else is going
  on.
- If upstream refuses a descriptor we have just made acceptable, it is
  checking something new, and the adapter says so on the console rather than
  looking like the original bug.

`usb_enum`'s verdict was updated in the same change, because it would
otherwise still print REJECT for a drive the build now accepts. It
distinguishes the three cases: accepted outright, accepted only because the
adapter is in the build, and genuinely rejected.

Unknown until it is on hardware: whether this drive then behaves. Being
claimed is necessary, not sufficient -- it is full speed and self-powered,
and the 27-sector `READ CD` ceiling and the EPX wedge are both properties of
the host, not the drive, so they should carry over unchanged. `stats` now
prints `claimed as ATAPI: subclass 0x02 presented as 0x06` when the adapter
has fired, which is the one-line confirmation to look for.

### The product display: SH1122 256x64 on SPI0

The 128x32 OLED was always a diagnostic readout -- drive state, underrun
count, laid out for whoever is debugging the thing. A 256x64 SH1122 arrived on
GPIO16-21 with the brief "treat this as a final product display", which is a
different job: what a listener looks at, showing what a CD player shows.

So both exist. `ui.c` keeps the diagnostic screen and `panel.c` is the new
one; they share the phase vocabulary (`ui_phase_t`, `ui_phase_word()`) on
purpose, because two names for the same eight states would drift.

#### Reading the datasheet rather than a vendor sketch

Two things came out of SH1122 V0.0 that would have been wrong from memory.

**The nibble order.** Figure 10 lays the RAM out as one byte per *pair* of
horizontally adjacent pixels, high nibble on the left:

```
Row   COL0 COL1  ---  COL254 COL255
0     D7 D6 D5 D4  D3 D2 D1 D0  ---
```

This is the detail worth testing, because getting it backwards is silent. The
panel still works, every pixel pair merely exchanged, and the result reads as
a slightly smeared display rather than an obvious fault. `test_panel.c` pins
it: pixel (0,0) at full brightness must be `0xF0`, pixel (1,0) must be `0x0F`.

**The clock ceiling is 4 MHz, not 16.** "System Buses Write Characteristics 3
(For the Serial Interface MPU)" gives tSCYC, the serial clock cycle, a minimum
of 250 ns. I had assumed 16 MHz, which would have been four times over spec on
a bus with no error reporting of any kind.

4 MHz makes a full 8 KiB frame 16.4 ms and one 1 KiB band 2.05 ms -- which is,
within a whisker, the 2.9 ms the SSD1306's page costs at 400 kHz. The same
send-one-unit-per-iteration shape applies for the same reason, and the
arithmetic landing in the same place is a good sign the structure was right.

Also noted, and acted on: tRW (reset low) min 5 us, tSAS/tSAH (the A0 setup
and hold) 150 ns, SPI mode 0 with D7 first, and BS2..BS0 = 000 for 4-wire SPI
-- the first thing to check if the panel stays dark.

#### There is no probe, and it changes the contract

The SSD1306 driver can ask whether a panel is there: an I2C address either
ACKs or it does not, and `ssd1306_init()` returning false is a real answer.

Four-wire SPI has no reply path at all. An empty header, a module with its
reset line shorted, and a working display are indistinguishable. So
`sh1122_init()` returns void, `sh1122_present()` answers the much weaker "the
GPIOs are configured and an init sequence has gone out", and nothing in the
firmware depends on the panel being real. The `panel` console command prints
the framebuffer over UART, and that dump is the only substitute for a probe.

#### What the screen shows

```
 y  1..15  CD-Text title, or TRACK n. Lid symbol right, title shortens for it
 y 19..43  disc icon, transport symbol, elapsed at scale 3, remaining at 2
 y 46..53  seek bar
 y 56..62  TRACK n OF m, and the buffer meter
```

Three decisions worth recording:

**The disc icon keys off `disc_busy()`, not the transport phase.** It turns
while a READ CD is actually outstanding, which during playback is the 17% of
the time the drive is refilling the ring, and sits still in the gaps. That is
what was asked for and it is also an honest picture of how little of the time
this architecture needs the drive.

**A lid opened mid-track does not wipe the title.** The ring holds 23 to 44
seconds and playback carries on out of PSRAM, so the music is still the
subject of the screen; only the symbol changes. The title becomes LID OPEN
only once there is nothing playing. Tested, because the tempting
implementation checks `lid_open` first and gets it backwards.

**Anti-aliased circles.** `sh1122_fb_disc()` and `_ring()` set boundary pixels
to a fraction of the grey by coverage. At the 11-pixel radius the disc icon
uses, a hard-edged circle is visibly a staircase and this is not -- which is
most of what 16 greys are for on a panel this size.

#### Fallout

The font moved to `font5x7.c/.h`. Two framebuffers of different depth both
want the same 64 glyphs and a second copy is a second thing to keep correct;
`SSD1306_GLYPH_W` and friends are now aliases so the existing tests and
callers did not have to change. The 371 `ssd1306_fb` checks and 1016 `ui`
checks passed unchanged afterwards, which is what made the refactor safe to
do at the same time as the new panel.

Cost: `play.uf2` 143,872 -> 159,232 bytes. SRAM 107 KB of 520 KB, of which the
new framebuffer and its shadow are 16 KB. Host tests 15 suites, `panel` adding
148 checks.

Not yet verified on hardware: everything above. The layout has been reviewed
as text, the nibble order and the band arithmetic are tested, and the init
sequence is derived from the datasheet rather than copied -- but no photons
have been emitted.

### Transport buttons on GPIO25..31

Seven momentary buttons, lowest pin to highest: play, seek reverse, seek
forward, stop, pause, previous, next. Section 8 of the proposal said
"Controls: none for the demo" with physical buttons as a stretch goal, so this
is that goal, arriving on the same day as the product display and for the same
reason -- the thing is starting to look like a product.

Five of the seven already existed as console commands and needed only
dispatch. Seek did not exist at all.

#### Two pure modules rather than one lump in play.c

`buttons.c` debounces and detects edges; `cd_seek.c` holds the rate ramp and
the cursor arithmetic. Both are host-tested, and both are the kind of code
that justifies the rule.

Debouncing in particular: the failure mode is one spurious track skip an hour,
it needs a real switch and a real finger to reproduce, and it leaves nothing
in a log. The tests drive the state machine with contact patterns a finger
cannot produce on demand -- a 3 ms bounce burst, a 19 ms glitch that must be
rejected, a 21 ms press that must not be, a button bouncing while another is
held, all seven shorted at once, and a press that straddles the 49-day wrap of
the millisecond counter.

The interval is in milliseconds, not poll counts. A shift register or an
integrator -- the two usual implementations -- are both tied to the poll rate,
so changing how often the main loop runs silently changes the debounce time.

#### Seek: silent scrub, committed once

A conventional CD player scans audibly because its read rate *is* its playback
rate. This one cannot do that cheaply: committing a position means resetting
the ring and pre-rolling again, about two seconds of drive work. Per step,
that makes the button useless.

So holding seek moves a cursor with the audio silenced and the display
following it, and the span is rebuilt exactly once, on release. One ring reset
for the whole gesture instead of one per step.

`transport_play()` became `transport_play_from(track, start_override)`, where
the override replaces the track's start LBA and leaves the span end alone.
That works because the position readout has always been `span_start +
ring.popped` -- moving `span_start` moves the player, and nothing else in the
producer or the consumer had to change. The override is a pointer rather than
a sentinel, because 0 is a perfectly good LBA on track 1 and "no override" has
to be distinguishable from "the very beginning".

The rate ramp is three discrete tiers rather than a curve:

```
held < 400 ms      8x real time   a tap moves a few seconds
held < 1500 ms    32x             about a track a second
held onwards     128x             a 74-minute disc in 35 s
```

Discrete because a smooth ramp makes the first gesture impossible: you cannot
tap for two seconds if the rate is still accelerating while you let go.

**The accumulator is not fussiness.** The buttons are polled every main-loop
iteration, so the elapsed time between polls is usually 0 or 1 ms. The obvious
`sectors = rate * elapsed_ms / 1000` truncates to zero on every one of those
at 8x, so the cursor would never move at the slow tier -- while appearing to
work perfectly at the fast one, which is the worst way for a bug to present.
`cd_seek_t` carries the remainder in thousandths of a sector. The test that
pins it runs a thousand 1 ms polls and one 1000 ms poll and requires them to
land on the same sector.

#### Decisions worth recording

**The pause BUTTON toggles; the `pause` COMMAND does not.** A physical pause
key that refuses to un-pause is a fault. `pause` on the console answering "not
playing" is useful feedback. The asymmetry is deliberate.

**Releasing seek always plays**, even if the player was paused when the
gesture started. Letting go of a seek button is an unambiguous "go from here",
and having it sometimes land in pause is worse than the inconsistency.

**A transport button cancels a gesture in progress.** Otherwise the seek
release would commit a position the user has just overridden by pressing stop.

**Both seek buttons down holds position** rather than picking one, and the
commit waits for the last of them to come up, so rolling a finger from one
onto the other does not end the gesture mid-way.

**One register read, not seven.** `gpio_get_all()` samples all seven at the
same instant, which matters when two are pressed together. A compile-time
check rejects a base pin that would push the range past GPIO31 and break that
assumption.

#### Wiring, and the one assumption

Assumed: each button shorts its pin to GND with the internal pull-up doing the
rest. `PICO_MEDIA_BTN_ACTIVE_LOW` in the board header is the single place to
change if they are wired the other way.

Boot prints the mapping, and if anything reads as pressed with nothing
touched, says so -- that being the signature of a miswired pin or a wrong
active level. `buttons` on the console dumps the raw and debounced masks per
pin, which is the wiring check.

Noted for the RP2350B: the ADC is on GPIO40-47, so GPIO26-29 are ordinary
digital pins here. On an RP2350A they would not be.

Cost: `play.uf2` 159,232 -> 165,888 bytes. Host tests 17 suites, `buttons`
adding 60 checks and `cd_seek` 143.

Not yet verified on hardware: all of it. One test needed fixing during the
run, and it was the test and not the code -- `SEC(100)` is 7500 sectors while
one second at the top seek tier is 9600, so the fixture had an impossible
range.

## C2 error pointers: checking the drive's own work

Everything verified so far proved that the bytes the drive handed over arrived
intact. The full-track CRC-32 matching cdparanoia at `f5856720`, the
`cdcmp.py` comparison at LBA 1000, the identical checksum either side of the
EPX patch -- all of it is about faithful transport. None of it says the drive
read the disc correctly in the first place.

A CD's only protection is CIRC, applied inside the drive. When CIRC cannot
correct a symbol the drive conceals it, interpolating between neighbours, and
hands over audio that looks perfectly healthy. Our CRC would checksum the
interpolated result and report success. The `0 silenced` in `stats` counts
*our* substitutions for sectors we could not read at all -- it has never had
anything to say about what the drive quietly patched up.

C2 error pointers close that gap. `READ CD` can return 294 bytes per sector
alongside the audio, one bit for each of the 2352 bytes, set when that byte was
not recoverable.

### What the standard actually says

Worth reading rather than remembering, because three details matter and two of
them are easy to get wrong. From MMC (X3T10/1048D, 26 April 1997):

Table 34 gives byte 9 of the CDB as `SYNC | Header Codes | User Data | EDC &
ECC | Error Field | Reserved` -- bit 7, bits 6-5, bit 4, bit 3, bits 2-1, bit
0. The existing `cdb[9] = 0x10` was the User Data bit; C2 is `|= 0x02`.

Table 36 defines the Error field. `01b` is "C2 error block data", and spells
out the bit order:

> There will be one bit for each byte in error in the sector (2352 total). The
> bit ordering is from the most significant bit to the least significant bit
> in each byte. The first bytes in the sector will be the first bits/bytes in
> the data stream.

MSB first, which is the opposite of the usual little-endian habit. Get it
backwards and the reports stay plausible -- the right *number* of bad bytes, in
the wrong places -- so nothing downstream would ever notice. It gets its own
test.

`10b` would add a Block Error Byte and a pad byte. Not used: that byte is only
the logical OR of the 294, and carrying two sources of the same truth is worse
than walking the block ourselves.

### The trap

The third detail is the one that changed the design. Table 36, same paragraph:

> If the drive does not support the C2 pointers (as reported in the mode sense
> capabilities page) the data returned shall be zero filled.

A drive with no C2 support returns 294 zero bytes. That is byte for byte
identical to a flawless sector. The command succeeds, the status is good,
nothing is reported anywhere. Build the feature without checking the capability
and the player shows a perfect error rate forever while measuring nothing at
all -- the same shape of silent success as the drive read cache defeating a
naive double-read.

The only honest answer is Mode Page 2Ah byte 5 bit 4, "C2 Pointers are
Supported". So `disc.c` now issues a `MODE SENSE (10)` for page 2Ah once per
drive -- a drive property, not a disc property -- from the idle poller rather
than chained onto the TOC read, so there is no ordering to get wrong and a
failure simply retries on the next tick. Every malformed, truncated or missing
response lands on "no C2": `cd_c2_from_mode_page()` returns false for
uncertainty, and the caller must treat that exactly like an answer of no. An
uncertain answer has to fail closed, because the data itself can never settle
it.

`cd_c2_stats_t` keeps the `supported` flag in the same struct as the counters
for the same reason. Printing "0 sectors flagged" without saying whether the
drive can flag anything is the failure mode, so the type makes it awkward.

### The ceiling moves, and lands in the same place

With C2 the stride is 2352 + 294 = 2646, so fewer sectors fit under the
65535-byte transfer ceiling that `msc_host.c`'s unchecked `uint16_t` cast
imposes. 24 x 2646 = 63504, and 25 would be 66150.

63504 is exactly what 27 x 2352 came to. 2646/2352 is 9/8, and 24 x 9 and
27 x 8 are both 216, so the largest useful transfer is the same size either
way and only the sector count changes. The staging buffer did not have to grow
by a byte -- there is a `_Static_assert` saying so, rather than a comment
hoping so.

`submit_next_chunk()` clamps the preference to whichever ceiling applies, so
toggling C2 cannot leave a stale over-size `chunk` setting behind, and the
completion path latches the stride it was issued with rather than reading it
live -- otherwise toggling the setting mid-command would make the completion
mis-slice the buffer it was handed.

### What it does and does not do yet

The C2 block sits immediately after each sector's 2352 audio bytes. It is
counted and dropped: the ring still holds audio only, so nothing downstream
has to know C2 was ever asked for. A `SEVERE` verdict -- 8 or more consecutive
bytes, or more than 32 in a sector -- gets a line on the console, because that
is a sector the drive could not fully recover going into the buffer to be
played as-is.

Acting on the verdict is deliberately not in this change. Using it to trigger
a re-read is the obvious next step and a change to the retry policy, which
deserves its own measurement rather than riding along with the plumbing. The
severity thresholds are named constants chosen by reasoning about audibility,
not by measurement, because nothing here has met a damaged disc yet.

### Verification

Host side: 107 new checks in `tests/test_cd_c2.c`, green on the first run. The
bit order from both ends and across byte boundaries, runs that span whole
`0xFF` bytes and runs that end exactly at the end of the sector, the severity
thresholds either side of their limits, and -- the ones that matter most --
every malformed Mode Page 2Ah failing closed: short buffer, missing page, page
truncated mid-way, page too short to reach byte 5, a block descriptor in front
of the page, and a block descriptor length that runs off the end.

Firmware builds clean, 165888 -> 171520 bytes.

One spec detail is not stated in the document at all: the order of the fields
*within* a returned sector. Every implementation puts the 2352 audio bytes
first and the C2 block after, and that is what the code assumes -- but an
assumption that would silently shift every sample 294 bytes out of phase is
not one to leave on "everyone does it this way".

So `dump` in sector_read learned to ask for C2 and strip it again before the
checksum. That makes the same range produce an *identical* crc32 with C2 on
and off if and only if the layout is as assumed, and it keeps tools/cdcmp.py
working unchanged. Measured on the AliExpress DVD-ROM at LBA 1000:

    dump: C2 0/16 sectors flagged, 0 bytes
    DUMP-BEGIN lba=1000 sectors=16 bytes=37632 crc32=d22a3ab9 c2=yes
    DUMP-END crc32=d22a3ab9 c2=yes

against `crc32=d22a3ab9` with `c2=no`. Three things at once: `bytes=37632` is
16 x 2352, so the 294-byte blocks really were found and removed; the checksum
is bit-identical to the plain read, so the audio was sliced in the right
place; and the drive answered a 2646-byte-stride command at all. Layout
confirmed by measurement rather than by convention.

`c2=yes|no` is printed in the DUMP framing itself, unconditionally, and that
was a lesson. The first run of this test *appeared* to pass -- matching
checksums -- while C2 was never enabled, because `c2 on` had silently parsed
as a bare `c2` (see below). A matching checksum is consistent with two very
different stories, and the evidence for which one happened must travel with
the result instead of being a separate line somebody has to notice.

### Two bugs this found, neither of them in the C2 code

**The probe restarted the host stack in a loop.** Raising the MODE SENSE
allocation to a flat 192 bytes made the drive stall the data phase instead of
short-transferring -- exactly the trap already written down a few lines above
`issue_toc_header()`, about READ TOC. The command timed out, the timeout set
`wedge_suspect`, the next command was refused, the stack restarted, the drive
re-enumerated, the TOC was re-read, and the probe fired again. Forever.

`caps_probed` was supposed to prevent a second attempt, but it is latched in
the completion handler and a timeout never reaches one. The first fix added an
attempt counter and was still wrong: the restart detaches the drive, and the
detach path clears per-drive state, so the counter reset on exactly the cycle
it existed to break. There are now two bounds -- two attempts per drive and
four per power cycle, the latter resettable only by `c2 retry` -- and page 2Ah
is read in two steps like the TOC, header first for the length. The probe also
waits for CD_MEDIA_READY now, rather than interrogating a drive that is still
spinning up.

**`word_is()` in sector_read.c never matched a second keyword.** It advanced
past the matched word but left the cursor on the following space, so `c2 on`
read as a bare `c2`. play.c had already found and fixed this when `cdtext raw`
was added; sector_read.c kept the old copy because nothing in it took a keyword
argument until now. That is what made a passing test meaningless.

### Showing read accuracy

Counting flagged *bytes* turned out to be the wrong headline. Four of them
might be one ruined sample or four separate ones, which is a difference a
listener would care about and the byte count cannot express. So `cd_c2` also
counts stereo frames: one frame is one 16-bit sample per channel, four bytes,
and 2352/4 = 588 per sector -- which `cd_audio.h` already named
`CD_FRAMES_PER_SECTOR`, so it is aliased with a `_Static_assert` rather than
defined twice.

The frame count is cheap to get exactly right. Four bytes to a frame and eight
bits to a C2 byte means each C2 byte covers exactly two whole frames, the high
nibble one and the low nibble the next, and no frame ever straddles a byte
boundary. So it is a nibble test, not a bit walk. That claim is worth a test
rather than a comment: flagging byte 3 and byte 4 -- adjacent bytes, different
frames, same C2 byte -- must report two frames, and one flagged byte in each
of the 588 frames must report all 588 from a quarter of the bytes.

Frames convert straight to time, which is what makes the console figure
readable:

    c2: 15000 sectors checked = 3:20 of audio, 8820000 samples
    c2: 0 samples concealed -- nothing the drive read was
    c2: unrecoverable, so the audio is as the disc records it

The denominator is spelled out rather than reduced to a percentage. At these
rates a percentage is all nines and tells nobody anything, whereas "3 samples
in 8,820,000" is a fact a person can weigh. When something is flagged the line
gives samples, the duration they represent in tenths of a millisecond, and a
ppm rate.

On the panel it is a footer readout, right-aligned in the gap between
"TRACK n OF m" and the BUF meter -- about 90 px that was already free. It has
**three** states, and the third is the entire point:

| state | shows |
|---|---|
| C2 supported, enabled, sectors seen, nothing flagged | `VERIFIED` |
| ...with frames flagged | `42 CONC` |
| C2 off, unsupported, or nothing read yet | nothing at all |

A two-state indicator here would be a lie. A drive with no C2 support returns
a zero-filled block, so "nothing was flagged" and "nothing was checked" are
byte-for-byte identical in the data -- and a panel that showed a tick for the
second would be reassuring with great confidence and no basis. `c2_checked`
exists to carry that distinction into the renderer, and the panel test asserts
there is no ink in that region at all when it is false.

The word is "VERIFIED" rather than "BIT PERFECT" deliberately. What C2 proves
is that nothing the drive read was unrecoverable, which is a statement about
concealment -- strong, and still the claim no 1x transport can make, because
acting on C2 needs time the real-time path does not have. It is not a
guarantee about every bit on the disc, and the panel should not imply one.

Adding the two fields also broke `panel_render()`'s positional initialiser for
`panel_status_t`, which was the warning doing its job: a positional list of a
dozen fields is one reordering away from silently assigning the wrong things.
It is designated now.

### Still outstanding

The detector has never fired. `0/16 flagged` on a healthy disc shows it does
not invent errors and that the whole path runs, but not that it can report one
-- and by the standard `cdcmp.py` set, a clean report means nothing until the
thing has been shown able to fail. That needs a disc with real damage. The
severity thresholds are guesses until then.

---

## A shared I2C bus, and a lifecycle for the devices on it

The trigger was a question rather than a bug: making a second I2C device
straightforward to add, with the WM8804 on a Digi+ Pro as the one in view. One
device never needs an abstraction; two do, and the second one was about to
arrive.

### What was already there, and what it could not do

`ssd1306.c` had most of the hard-won parts already. Every transfer bounded by
a 5 ms timeout, because a header-wired panel can be absent and then there are
no bus pull-ups at all. Both address strappings probed, because an unanswered
open item asked whether the M1 footprint was populated as well as J9. A
give-up after eight consecutive failures, because the point is to stop
spending milliseconds per frame in the loop that feeds the DAC.

Three things it could not do:

1. **Share.** `ssd1306_init()` called `i2c_init()` itself, so with a second
   device on I2C1 whichever initialised last reconfigured the controller, and
   the baud lived in one driver's private `#define`.
2. **Come back.** `present` only ever went true to false. A panel pulled off
   and pushed back on stayed gone until reboot.
3. **Check anything.** There was no read-back at all, so "configured once at
   boot" was the strongest claim available.

### The split

`i2c_bus.c` owns the controller, the pins, the 400 kHz baud, the timeout, an
address scan and bus recovery. `i2c_dev.c` owns the policy and is **pure** --
no SDK headers, no transfers, just three caller-supplied callbacks sequenced
and counted. That line is where it has to be: the policy is the part worth
testing and the bus is the part that cannot be tested on a host.

The device-specific part is three callbacks:

```c
i2c_dev_op_fn probe;      /* required: does the address acknowledge */
i2c_dev_op_fn configure;  /* required: apply the whole register set */
i2c_dev_op_fn verify;     /* optional: read back; NULL = cannot be read */
```

`verify` being optional is the honest part. The SSD1306 is effectively
write-only -- its probe sends 0xE3 purely to collect an address ACK -- so for
it the strongest available statement is "still answering", which is **not**
"still configured". `i2c_dev_verifiable()` exists so a status line can tell
those apart instead of implying the stronger one.

### The asymmetry in the state machine

A device that stops answering returns to `ABSENT` and is re-probed on an
interval, so it can come back. A device that answers but will not take its
configuration goes to `FAILED` and stays there, generating no further bus
traffic however long it runs. The reason is that re-probing would find it
again immediately and retry forever, and a device in that state is a wiring
or a register-map fault -- neither of which is fixed by waiting.

`i2c_dev_report(ok, now_ms)` lets a driver's own hot path feed the same
counters the periodic check uses. That is the whole point of the module: a
driver keeping a parallel failure count will eventually disagree with this
one, and the two figures printed side by side in the same status line look
exactly like a bug in the bus.

### A bug the wrap test found, in the module rather than the test

`i2c_dev_init()` originally set `next_due_ms = 0` as a "due immediately"
sentinel. Due-ness is a wrap-safe signed comparison -- `(int32_t)(now - when)
>= 0`, the same trick `buttons.c` uses -- and against a sentinel of 0 that
reads as **not yet due** for any `now` above 0x80000000. A device attached
more than 24.8 days after boot would never have been probed at all.

The test that caught it starts the clock at 0xFFFFF000 and expects the first
`task()` to find the device. It failed, correctly. The fix is a `scheduled`
flag: an unscheduled device is always due, and no sentinel value has to stand
in for that. All timestamp writes now go through one `schedule()` helper, so
there is exactly one assignment to `next_due_ms` in the file.

### Verification

- `test_i2c_dev.c`, **202 checks**: finding and configuring; an absent device
  retried rather than abandoned; configuration that keeps failing giving up
  and then staying silent; drift reconfigured in place; a device that vanishes
  declared lost and then found again; a write-only device falling back to the
  address ACK and never claiming `verified_ever`; reported transfers feeding
  the same counters, including 50 alternating failures and successes never
  accumulating to a loss; the 32-bit wrap; descriptor defaults; and null
  arguments refused.
- The SSD1306 migrated onto both modules as the first customer, with its
  public API unchanged -- `play.c` needed no edits for it. Its address search
  moved into the policy's `probe` callback, which is what makes reattachment
  work and keeps the "which addresses answered" report truthful rather than
  frozen at boot.
- New console command `i2c [scan|recover]`. The scan is worth having for its
  own sake: it is the difference between "the datasheet says 0x3B" and
  knowing, and the WM8804's address on that board is not documented by
  HiFiBerry while 0x3C is already taken.
- Firmware builds with zero warnings, `play.uf2` 180,736 bytes. All 19 host
  suites pass.

### Still outstanding

None of the I2C work has been on hardware. The scan, the recovery clocking
and the reattachment path are all untested against a real bus -- and bus
recovery in particular is the kind of code that is easy to write and hard to
know is right without deliberately wedging SDA low to watch it work.
