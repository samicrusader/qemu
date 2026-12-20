# MSN TV 2 (RCA RM4100, "Box2") on QEMU: `-M msntv2`

Running notes for the msntv2 branch. Sources, in order of trust: the BIOS itself
(retail `msntv_bios_v1.387.bin` = NXT's `bios-retail.bin`, md5 4e88c7fe...),
NXT's own Box2 drivers (`B:\Source\zefie\NXT\Src\Hardware\Box2`, NXT's
`Tools/MsnTv2*.py`), and the Intel/SMSC/Conexant datasheets.
**msntv2-emu (webtv-emu) is NOT a source: do not read or copy it.**

Addresses below are BIOS VAs unless marked "file". Main image VA = file
offset + 0x7fee40 (the boot block copies file 0x11c0..+0xc6680 to 0x800000).
IDA: `.msntv2-work/bios-retail.elf` (built by bios2elf.py: boot block at
0xf0000, RAM copy at 0x800000, whole FWH at 0xfff00000).

## Hardware (what the BIOS insists on)

| BDF | ID | Notes |
|---|---|---|
| 00:00.0 | 8086:3575 | 82830M host. Class 0600, subclass byte 0x0a must be 00 |
| 00:02.0 | 8086:3577 | i830 IGD, class word 0x0a = 0x0300. GMADR 0xf0000000, MMADR 0xfeb00000 (NXT) |
| 00:1d.0 | 8086:24c2 | UHCI #1: the two user USB ports |
| 00:1d.1 | 8086:24c4 | UHCI #2: SSID 8086:24c0, class 0c03, reg 0x60 >= 0x10, ports empty (PORTSC == 0x0080) |
| 00:1d.2 | 8086:24c7 | UHCI #3: as #2 |
| 00:1d.7 | 8086:24cd | EHCI (NXT leaves CONFIGFLAG clear) |
| 00:1e.0 | 8086:244e | hub interface to PCI bridge |
| 00:1f.0 | 8086:24c0 | LPC |
| 00:1f.1 | 8086:24cb | IDE; CF card is primary master (IDENTIFY word 0 0x848a) |
| 00:1f.3 | 8086:24c3 | SMBus; BIOS puts its BAR (0x20) at 0x2000 |
| 00:1f.5 | 8086:24c5 | AC'97, codec STAC9767 |
| 01:08.0 | 8086:103a | ICH4 LAN (8255x + 82562 PHY), 93C46 EEPROM holds the MAC |

ICH4 functions are checked against the BIOS's own ID tables (sub_82C030,
sub_82CDD4, sub_82BE38): a wrong ID or revision is a POST error.

- Super I/O: SMSC LPC47M192 at 0x2e/0x2f (enter 0x55, exit 0xaa). CR20 must
  be 0x60 (or 0x51 = "no straps"). sub_82C3C8 checks CR26/27 == 0x002e, moves
  the config port to 0x4e via CR26/27, reads it there, and moves it back.
  Runtime registers (LDN 0x0a) hold the board-version GPIO straps (NXT
  Box2Identity.c: GP 0x30/0x2d/0x3e -> 4/2/1). COM1 0x3f8 = debug/diag
  serial; COM2 0x2f8 IRQ3 = Conexant CX81801 Hayes modem. LPT 0x378
  IRQ7 (LDN 3): front-panel LEDs on data bits 0-2 (active low,
  sub_82BBA8) and the front-panel PIC.
- TV encoder: Conexant CX25873 ("Aquila Lite w/ MacroVision"), I2C address
  0x88 on i830 GPIOB (MMIO 0x5014), bit banged (sub_840B74). Check (sub_82E160):
  reg 0 >> 5 == 5, reg 4 & 0x42 == 0 (no PAL/SECAM), reg 0x28 reads back.
  Writes to reg 0x6c have bit 6 forced on (sub_82E024).
- Front panel PIC (version via sub_8305CC/sub_83F2F8; programming via LPT).
  The front panel's keys/IR go through the 8042 ports (NXT Box2Uhci.c).
- FWH: 1 MB at 0xfff00000 (ICH4 FWH decode). The top 64 KB is also seen at
  0xf0000 (reset: `jmp f000:3000`).
- RAM 128 MB, SDRAM. The CPU is a Celeron 733 (P6). The boot block checks
  GenuineIntel family 6 and programs the MTRRs (MTRRcap bits 8 and 3 must
  be set).

## Boot block (file 0xf0000-0xfffff, physical 0xf0000)

```
fffffff0  jmp f000:3000
f3000     lgdt, CR0.PE, ljmp 8:f3033 (flat 32-bit), jmp f3e60
f3e60     stackless chain (return in EBX, MM7 for nesting):
  f3e97   SIO: LDN 7 (KBC) activate. 8042 status bit 2 (warm) -> CF9 = 6.
          8042 command byte 0x45
  f399c   CPUID / MTRR setup, FPU init
  f34e0   -> f36f0 (PCI register table at f3612.., POST codes via f3e5c)
  f3524   back to real mode, far jump F002:0000 = DRAM init (Intel 830M MRC)
  f3e88   ESP = 0xa0000, call f308c (copy main image to 0x800000,
          clear BSS), jmp 0x83f500
f3e5c     out 0x80, al (POST code); MRC failure = 0xbc then hlt
```

DRAM init (file 0xf0020, 16-bit, stack = return IP in SP):
- SMBus 00:1f.3 BAR 0x20 = 0x2000, HOSTC 0x40 |= 1, PCICMD |= IO.
- ICH4 PMBASE (1f.0 0x40) = 0x1000, ACPI_CNTL (0x44) = 0x10.
- Reads SPD over SMBus (f0c54): byte 2 must be 4 (SDRAM), bytes 0x12, 0x15...
  so the machine needs an SPD EEPROM at 0x50.
- Programs 830M DRB 0x60-0x65, DRA 0x70-0x72, DRT 0x78, DRC 0x7c and clears
  0x58-0x5f (FDHC, PAM0-6). Touches PMBASE+0x38.

## Boot of NK.BIN (NXT Tools/MsnTv2Payload.py, MsnTv2BootSig.py)

BIOS reads BOOT.SIG + NK.BIN from the BOOT partition (FAT16, CF p1), checks
MD5 (retail also RSA; bios-emac/bios-zefie patch it out), inflates its ROMBO
eboot to 0x60000 and jumps there; ROMBO copies the B000FF records and calls
the entry, flat 32-bit PM, paging off.

## DRAM / SMBus devices the BIOS needs

- 128 MB: no SPD at all. The board table at file 0xf3350 says socket 0 =
  SMBus 0x50, socket 1 = the ROM SPD at file 0xf3240 (128 MB, 13/9, one row,
  PC133), socket 2 = 0x52. A real EEPROM at 0x50 looks like extra DIMMs.
  256 MB adds an SPD at 0x50 matching the timing table at file 0xf0210.
- SMBus 0x69: CK-408 clock chip (byte 0 = 7); 0x2d: hardware monitor
  (0x3e = 0x55, 0x3f = 0x20). Missing, POST error 152, whose error screen
  then trips the BIOS bug below.

## POST self test (sub_8309C8)

Runs in this order; the first failure is the error code shown/printed
("POST Err 0x%02X (%d)" on COM1):

| Code | Test | What it needs |
|---|---|---|
| 138, 139, 135, 136, 131, 143, 144 | PCI IDs, SIO, DRAM, flash, ... | the hardware table above |
| 133 | sub_82FD50: COM2 + modem | both UARTs (scratch register test), then sub_818B18 sends `ATE0V1` and wants the echo or `OK`, then `ATE0V0`. msntv2-modem.c answers |
| 137 | sub_82FDA8 | |
| 140 | sub_82FE14: 2097 writes to port EBh | must take 1..10 ticks of the 1 ms PIT tick (0x9900c, IRQ0, PIT 1193) |
| 141 | sub_82FE60: RTC/CMOS | |
| 142, 146, 147, 148 | ..., USB (146) | |
| 145 | sub_8308B4: LPT data latch at 378h | an SPP port: writes 2,4,..,80h with STROBE set and reads them back |
| (none) | sub_8305CC: front-panel PIC12F629 | over LPT; failure is not fatal |

sub_82BA3C checks the SIO's LPT is LDN 3 at 378h, SPP (CR F0 = 0).

## BIOS bugs worth knowing

- `813bcc` / `813cb0` point the address map global (0x98ff4) at a stack
  buffer and never restore it; the next IGD reservation (sub_853678) then
  writes into a dead stack frame. Only reached on the POST error path (the
  error screen's heap init), where it looks like a jump to 0 or 0x80000091.
- Timer callback list removal (f8948) only unlinks the head (list unused).
- IDT vectors 0-0x7f all point at offset 0.

## Display

The BIOS carries Intel's IEGD driver (ring buffer with MI_DISPLAY_BUFFER_INFO
flips, "PD set_power" port drivers). Its DPMS code uses byte accesses:
DSPACNTR's enable byte at 70183h, ADPA's DPMS byte at 61101h, so the i830
MMIO must merge sub-dword writes into the register (msntv2-i830.c), or the
plane ends up disabled (black screen) after the first DPMS cycle. The GTT
lives in stolen RAM at PGTBL_CTL (the BIOS writes PTEs straight to RAM);
its 640x480x32 surface is at 0x7e00000.

## Main loop (sub_802470)

POST, then "C" on COM1, then waits for the power key (scancodes 235/237 from
the 8042) or powers on by itself after 3 s ("P"). Power on: sub_801924, then
boot from CF (sub_826CAC: BOOT.SIG + NK.BIN), else the network update
(sub_80F098), else the "Unable to contact MSN TV service" screen. The UI
polls the 8042 (port 64h) and COM1 (POST 42h/46h in sub_82ABB8, every pass).

## Stock CE (5.6.7021)

- AC'97 must report INTB: the BIOS writes the interrupt line from the pin,
  CE's audio driver hooks that line, and the ICH4 routes the function to
  PIRQB (IRQ 9) whatever the model says. With INTA it got IRQ 10, IRQ 9
  went unclaimed, and CE's OAL ISR (802cb0xx: no SYSINTR, so it is not
  masked, EOI with IF set) nested on the level-triggered line until the
  kernel stack ran into the IDT at 815ee140: #GP, #DF, triple fault, a
  reboot about 20 s after TVShell starts.
- LAN EEPROM (OAL 802cd5xx-802cdbxx): words 0-63 sum to BABAh; words
  16-19 are 8 bytes of hardware entropy and words 20-21 their CRC-32
  (initial value 0, final complement; low word first). A mismatch is
  IOCTL_HAL_GET_HWENTROPY failing, which the shell shows as "Ethernet
  Adapter Failure". -M msntv2 fills them from the MAC (eepro100
  x-eeprom-words), so `-nic ...,mac=` picks a box identity.
- The display driver (ddi_iceg) draws with the ring: XY_COLOR_BLT and
  XY_SRC_COPY_BLT into the plane, fences via MI_STORE_DATA_INDEX into the
  status page (HWS_PGA), 3D state at start-up. msntv2-i830.c runs the ring
  when TAIL is written.
- Audio: CE's AC'97 driver keeps LVI at 31 and zeroes the length of each
  buffer it has played until it refills it (IOC and BUP left set). The
  ac97 model used to step over one empty buffer per audio callback (10
  ms), so after any underrun it played at about a third of the rate: the
  sound lagged further and further and CE's wave threads stalled. An
  empty buffer now completes at once (with its IOC) and the walk goes on;
  the boot jingle plays 2.78 s of samples in 2.70 s. ac97 has trace
  events now (ac97_fetch_bd, ac97_transfer, ac97_nam_write,
  ac97_open_voice).
- The NIC driver (E100CE5, an Intel PRO/100 NDIS 5 miniport) needed three
  eepro100 fixes before MiniportInitialize succeeded and the shell saw a
  LAN adapter:
  - It forces the MAC revision to 8 for any device ID but 1229/1059/1029
    (sub_2ACF37C) and so polls for the dump-and-reset completion word at
    offset 80 (TCO counters), before its first Configure. The i82801
    model now comes up with configure byte 6 bit 2 set, and the dump size
    follows every Configure (byte 6 bits 5 and 2, per the SDM's table).
  - CU command 30h starts the high priority queue (the open SDM only
    documents CUS 11, "HQP active"). Init puts one CB with S and I there
    and waits 0.5 s for its C bit, then fails. eepro100 walks the HPQ in
    place and restores the low priority queue after; HPQ resume isn't
    modelled (unseen so far).
  - With an extended TCB (byte 6 bit 4 clear) it sends simplified-mode
    frames with the data after the 8-dword TCB; eepro100 read it from
    offset 10h and sent 16 zero bytes in front of every ARP.
  It then gets an address by DHCP. Registration's broadband path looks up
  headwaiter.trusted.msntv.msn.com, which no longer resolves (SERVFAIL),
  so it stops at ConnectError (WAN error 29) until DNS points at a
  service.

## WHPX

What it took (2026-12-14):
- PAM 10b (read FWH, write DRAM) is a ROM device holding a copy of the PCI
  side, so the boot block can execute from the F segment while it shadows
  itself (an accelerator can't execute from an I/O region).
- accel/whpx: a read-only alias of RAM (PAM 01b) is mapped read-only
  (section->readonly, not just the region's own flag).
- target/i386/emulate: an access to a physical address nothing decodes
  completes as on a PC (writes dropped, reads all ones). It used to fail
  the instruction, so CE's RAM-sizing MOVS past 128 MB re-ran forever.
- target/i386/whpx: no BQL in pre-run when there is nothing to inject.
- util/qemu-timer.c (Windows): qemu_poll_ns() waits on a high-resolution
  waitable timer, not g_poll()'s whole (rounded-up) milliseconds. The 1 kHz
  PIT used to come late in bursts and the 8259 dropped a third of the
  ticks, under TCG too (the BIOS's "1 ms" counter ran at ~680 Hz).

Every port access is a VM exit: about 6.5 us here (VBS with Credential
Guard on; QEMU's share is ~0.6 us), against ~1 us for an LPC cycle. Two
places that matter, both handled the way webtv-emu's MSN TV 2 machine does
(its idea, our code):
- POST test 140 times 2097 writes to EBh (1-10 ms of PIT ticks). Within a
  burst of delay-port accesses, what an access took beyond io-delay-ns is
  taken off the virtual clock (cpu_clock_stall(): the clock stands still
  for that long, never goes backwards), so the PIT sees LPC timing. Only
  the test writes EBh (2097 writes in a whole stock boot under TCG).
- The BIOS reads NK.BIN with one IN per word. A WHPX hook on single IN
  exits (whpx_set_pio_in_hook) lets the machine finish that loop, which it
  knows by its code bytes, in one exit: stock 5.6 now boots in seconds
  instead of ~2.5 min.
WHPX doorbells only match memory writes, not ports, so the exits can't be
avoided. Both BIOSes (retail, emac) and bios-zefie (NXT) POST clean under
WHPX; once (bios-emac, first run) the end-of-POST RTC/tick check fell back
to its 10 s RTC test, which passed.

Host note: when Windows has no audio recording device, SDL/WASAPI takes
8 s to fail each AC'97 input voice at every reset; use -audio none (or an
-audiodev without input).

## Running it

```
qemu-system-x86_64 -M msntv2 -bios bios-zefie.bin -nic user \
  -drive file=cf.img,format=raw,if=ide,index=0 -serial stdio
```

Use an image full of zeros (`dd`), not a `truncate`d one, on Windows
hosts: NTFS zero-fills a sparse-looking file up to the first write past
its valid data, and that stall outlasts the BIOS's IDE timeout (POST 131,
"TestFlashSector N failed", status D0). A blank image is fine: the BIOS
lays out the MBR and BOOT itself, then
bios-zefie downloads NXT from zefie's server (about 2 minutes on TCG) and
boots NXT's stage 2 menu; Enter starts WebTV NXT. COM2 is the CX81801
(msntv2-modem) unless a second `-serial` is given; `-parallel` is the
front-panel LPT.

## Status

- [x] machine skeleton reaches the main image (0x83f500)
- [x] POST clean on COM1 (front-panel PIC test still fails, not fatal)
- [x] display (i830 + CX25873)
- [x] network update (bios-zefie, -nic user, onboard 82801DB LAN)
- [x] NXT boots (bios-zefie): stage 2, then WebTV NXT
- [x] stock CE from the network: bios-emac (msntv2.webtv.onl) installs
      5.6.7021 on a blank card and it boots to registration
- [x] stock CE's LAN (E100CE5): binds, DHCP, DNS; registration needs a
      service answering headwaiter.trusted.msntv.msn.com
- [ ] front-panel PIC12F629 on the LPT (LEDs, power key, progpic)
- [ ] SIO-driven UART/LPT placement (fixed at 3F8h/2F8h/378h now)
- [x] WHPX: stock CE (bios-emac) and NXT (bios-zefie) boot (see "WHPX")
