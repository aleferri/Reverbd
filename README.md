# Revèrbd: Broadcom devices talking on one air

Revèrbd (Reverse Engineering Air Broadcom Device) runs two or more Broadcom
boards in QEMU, each with its own driver and the virtual chip (b43-tools'
`interpreter/vchip.py`) under it, and puts them on one simulated air. A pair of devices that talk on the bench
should talk here too, by the rules of 802.11. When they don't, the model has a hole.
When they keep a link up and exchange valid frames for a long time, the model behaves
as the hardware does, at least as far as the pair can tell.

It works in two phases. Phase 1 gives every chip and board a folder: which `wl` drives it,
its backplane, the QEMU host it boots on, and the capture whose reads it replays. Phase 2 is
the air, a packet switcher that every node's chip transmits on. A Lua script sets up the
nodes and the events of a run.

    qemu/          the QEMU devices, machines and hosts (qemu/README.md), the
                   chip's boards served by b43-tools
    reverbd/       the air, the chips' and boards' folders, the scripts, the
                   guest's agent, the tests
    b43-tools/     the submodule (branch vchip): the virtual chip, boardd.py,
                   boardx.py; $B43_TOOLS takes another checkout

    git clone --recursive https://github.com/aleferri/reverbd.git

    QEMU (host kernel + wl)          QEMU (host kernel + wl)
       | bcm-board socket               | bcm-board socket
    boardx.py: backplane (bus.txt),   boardx.py: ...
      capture replay, vchip D11         vchip D11
       | airport.py                     | airport.py
       +------------ air.py -------------+--- beacons (no chip)
                  medium.py, oracle.py, ppdu.py
                        |
                   script.py (Lua)


## Phase 1: chips and boards

    chips/bcmNNNN-revR/bus.txt     the backplane (b43-tools' interpreter/busfile.py)
    chips/bcmNNNN-revR/wl.txt      the wl builds: those that attach it here, and those
                                   each capture was made with
    boards/BOARD/board.txt         chip, host, wl, PCI IDs, capture, nvram,
                                   permutations, the host's run line

The folders are in `reverbd/`, their formats in `spec.py` and b43-tools'
`interpreter/busfile.py`, all of them plain text. A
`bus.txt` holds what `backplane.py`'s CHIPS holds for an AI chip (identification,
capabilities, PMU, the EROM's components or its words as read, the D11, the radio and
PHY identity registers). For an SSB chip it holds the cores' IDHIGH instead. `boardd.py
--bus FILE` takes one in place of `--chip` or `--ssb-ids`, so the board that wl or
b43-next attaches is the one the file describes.

`prepare.py TRACES` makes a folder for each chip directory of b43-next-traces. It writes
`bus.txt` from CHIPS where it has the chip, and the `captured` lines of `wl.txt` from
each board's `wl-revinfo.txt`. Everything else in those files is written by hand.
`--check` writes nothing. It reports a `bus.txt` that differs from CHIPS (compared by the
EROM it generates and every other key), stale `captured` lines, and any board that names
a chip, wl, host or trace path that is not there.

A board's `set`, `rand`, `rand-kind` and `seed` lines are its active permutations:
`boardx.py`'s overrides of the capture's reads (`b43-tools/pmap/README.md`). They go to the
board's options with the bus.

| board         | chip          | host      | wl             | on the air                                  |
|---------------|---------------|-----------|----------------|---------------------------------------------|
| compaq-cq57   | bcm4313-rev1  | d6220     | 7.14.89.14     | yes: AP, beacons and associates (d6220.md)  |
| hp-550        | bcm4312-rev1  | e1200     | 5.60.120.19    | yes: station, joins and sends (e1200.md)    |
| r6400v2       | bcm4331-rev2  | northstar | 7.14.164.18    | yes: corerev 29                             |
| rt-ac56u      | bcm43217-rev0 | northstar | 7.14.164.18    | untried: corerev 30, phase 1 beacons        |
| rt-ac56u-pcie | bcm43217-rev0 | pc        | b43-next       | untried on the air: AP up, HT40+ beacons    |
| rt-ac56u-asus | bcm43217-rev0 | asuswrt   | 6.37.14.126    | untried on the air: AP up, HT40+ beacons    |
| hp-182c       | bcm43228-rev0 | pc        | b43-next       | no: AP up on 36 HT40+, suspends unanswered  |
| hp-182c-d6220 | bcm43228-rev0 | d6220     | 7.14.89.14     | no: Malta, AP up, suspends unanswered       |
| tg582n        | bcm43228-rev0 | tg582n    | 5.100.96       | untried on the air: AP up on 6 HT20; b43-tools' station does WPS, WPA2 and DHCP |
| hp-2230       | bcm43142-rev1 | pc        | 6.30.223.271   | yes: corerev 33, no bus.txt (capture only)  |
| r7000         | bcm4360-rev3  | northstar | 7.14.164.18    | no: corerev 42 has no TX engine model       |
| askey-rtv1907 | bcm43664-rev4 | fastgate  | 10.10.122.309  | no: dongled skips idle time                 |
| askey-rtv1907-pcie | bcm43664-rev4 | pc | b43-next (b67) | yes: corerev 65, AP and station (b67-ap-sta.lua) |
| rax50v2       | bcm63178-rev2 | rax50v2   | 17.10.188.6401 | no: corerev 130, up, TX and RX not read     |
| rt-ax56u      | bcm63178-rev2 | rax50v2   | 17.10.188.6401 | no: corerev 130, up, TX and RX not read     |
| rt-ax56u-5g   | bcm63178-rev2 | rax50v2   | 17.10.188.6401 | no: corerev 130, up, TX and RX not read     |

The chips 43602 and 4352 have traces but no board that boots them yet. The BCM63178's
boards, the RAX50v2's integrated WLAN and the RT-AX56U's two, have no bus.txt: the D11 is
the virtual chip with b43-tools' corerev 130 profile, the rest of the backplane the
capture, and wl comes up on each.


## Phase 2: the air

### Nodes and time

A node is a board process run with `--air SOCKET --node NAME`: `airport.py` attaches to
its virtual chip as `accesspoint.py` does, but connects it to `air.py`. Each chip has its
own clock, set by its QEMU's virtual time (`-icount`). The air keeps these clocks
together conservatively, so that no chip ever runs past a frame it should have heard.

- A frame that starts at s on one antenna reaches the others at s + L. L is the lookahead,
  1 µs by default, within 802.11's aAirPropagationTime.
- A chip cannot answer a frame sooner than R after the frame starts (its preamble, 20 µs).
- A node asks to run to a stop of its own choosing. The air lets it go once no other node
  can still put a frame on its antenna before that stop. Algorithm and protocol are at
  the head of `air.py`.
- The air decides only when a node goes, never where it stops. So the chips run in the
  same stretches in every run, and a run repeats exactly.

A chip promises silence where the model knows it (airport.py): until its host's time
while its PSM does not run, and until its next event (the TBTT, a timer, the end of a
nap) while it is idle with nothing on its way. Else its stretches are 1 µs long, which
is correct but slow: a busy ucode still leaves its loop on timers the model does not
expose, such as the retries of an unacknowledged frame after their backoff. The two-chip
test caught exactly that when an idle chip was trusted. A promise can ask for a stop
past what the others cover while a frame on its way to it holds its sender back: once
every node waits and none may go, the one furthest behind goes to its horizon. A node
whose board left (a guest that powered off) holds nobody back.

Script events are barriers. Every node stops at the event's time, and the event applies
before any frame that starts after it.

### Frames

What a chip hands its PHY goes on the air in two steps:

- `X`: when the TX engine launches the frame (`txe.py`'s `on_air()`), with its start and
  its PHY control word.
- `U`: once its preamble is out and the MPDU streams. This is the final content, after the
  template modifications. The Retry bit of a retransmission, for example, is set during
  the preamble.

The TX engine appends the FCS, which the PLCP counts and neither b43 nor wl writes.

A receiving node gets each frame in up to three messages:

- `D` at s + L, with its power at the antenna and its air time.
- `U` if the frame changed after launch.
- `C` with its fate, before the chip reaches its end.

Before corerev 40, the address match that raises COND_RX_RAMATCH and COND_RX_BSSMATCH
comes from what the driver writes to 0x420 and 0x422 (brcmsmac's `rcm_ctl` and
`rcm_mat_data`, b43's MACFILTER). This is a reading of the drivers. From corerev 40,
`rxe.py` looks the frame up in the AMT itself.

### The medium (`medium.py`)

- **Chanspec.** A node sits on a chanspec ("6/20", "1/40u", "36/80"), at a position and a
  transmit power.
- **Power at a receiver.** A frame's power at each receiver is the transmit power minus
  the path loss, minus what of the transmit spectrum falls outside the receiver's band.
  The path loss is log-distance from the free-space loss at 1 m, or a link's fixed
  attenuation. The spectrum uses the 802.11 transmit masks, so overlapping and adjacent
  channels interfere by their leaked power.
- **Who hears it.** A receiver's PHY syncs on a frame that came on its primary channel,
  at a bandwidth it receives, above the noise by what 6 Mb/s needs.
- **Who decodes it.** It decodes the frame if its SINR, against every other frame on the
  air meanwhile, reaches what the rate needs. The requirement is the standard's
  sensitivity over the noise of its reference receiver.
- **Random loss.** A link loses frames with probability `loss`, either as `fcs` (heard
  with a bad FCS) or `drop` (not heard at all). The draw comes from a generator seeded
  by the script's seed, the sender, its frame number and the receiver, so it is the same
  in every run.
- **Topology changes.** What a frame meets is fixed when it goes on the air, so a change
  of topology applies from the next frame.

`air.Beacons` is a BSS with no chip behind it. Its beacons put traffic on a channel of
their own, or on one that overlaps the nodes'.

### What is valid (`ppdu.py`, `oracle.py`)

The air checks every PPDU against 802.11 on its own, without the model's air times:

- **PLCP:** the OFDM rate and length, the CCK signal, service and length, and HT-SIG with
  its CRC.
- **A-MPDU:** its delimiters.
- **Each MPDU:** its FCS, frame control and length.

A malformed PPDU never reaches the air. The oracle reports these findings:

| finding     | what                                                                |
|-------------|---------------------------------------------------------------------|
| malformed   | a PPDU the checks reject                                            |
| airtime     | the TX engine ends a frame more than 1 µs from where its PLCP ends it |
| causality   | a frame that starts before its sender's promise                     |
| response    | an ACK, CTS or Block Ack not SIFS ± 0.9 µs after what it answers    |
| retry       | a frame sent again without the Retry bit                            |

The oracle also counts the frames each node decoded from each other, by type, for the
script's expectations.


## Scripts (`script.py`)

    reverbd/script.py reverbd/examples/ap-sta.lua --traces ../b43-next-traces --out RUN
    reverbd/script.py reverbd/examples/ap-sta.lua --traces ../b43-next-traces --dry-run
    reverbd/script.py reverbd/examples/ap-sta.lua --out RUN --manual   # start the boards yourself

Scripts are Lua, through `lupa` (`pip install lupa`). They provide `air{}`, `node "x"
{board=, chanspec=, pos=, txpower=, boot={...}}`, `beacons "n" {...}`, `link(a, b, {...})`,
`at(t, fn)`, `every(dt, fn)`, `n:move{}`, `n:power()`, `n:sh()`, `log()`, `now()`, `expect{}` and
`run{until_s=}`. The full list is at the head of `script.py`.

For each node, the script makes the mmiotrace from the board's capture into `RUN/NODE/`
and starts the board's run line with `--air` and `--node`. After the run it prints the
oracle's report, then each expectation. The exit status is 1 if an expectation fails.

`examples/ap-sta.lua` runs the CQ57's 4313 as an AP against the HP 550's 4312 as a
station. They are on channel 6, with a BSS on channel 3 overlapping them, 1% loss, and
the station walking away halfway through. The AP's `rc.ap` (`qemu/d6220.md`) has to
name the SSID `b43test` and answer on 10.0.0.1.

### The guest's commands

A board's boot commands (`{cmds}` in its run line) go in as they do today: through the
shell on the serial port (`qemu/e1200/drive.py`), or the initramfs' rc scripts. A command
at a scripted time, `n:sh("wl assoc")`, goes through the board instead:

- The script's event posts it at its barrier, and the air hands it to the node's board
  with the go past that time.
- The board keeps it in a mailbox at BAR0 0x3F40, in the fixed ChipCommon window just
  past `init.c`'s step marks (b43-tools' `interpreter/airport.py` has the registers).
- The guest's agent (`reverbd/agent/agent.c`) polls the mailbox and runs the command
  through `/bin/sh`. What it prints and its exit status go back through the mailbox to
  the air, and from there to the report and to `expect { node = n, commands = "ok" }`
  and `expect { node = n, output = "regex" }`.

Every mailbox access is a board access at the guest's virtual time, so a command reaches
the guest at the same instruction in every run. Wall-clock time decides when a serial
port's bytes arrive, so the serial port can't do this.

What it costs:

- The agent has to be built for each host's libc (static, like `wltx`) and put into its
  image. It maps the BAR from sysfs `resource0`, as `qemu/northstar/init.c` does, or
  through `/dev/mem` on linux 2.4.
- The agent's polls are accesses the real card never saw. The board answers them before
  the capture's replay, which never sees them, but they cost the guest time and a
  round trip on the board's socket each.
- A command reaches the guest only at the agent's next look, POLL_US later at most.
- The mailbox exists only on boards with a 16 KiB BAR0. A WLAN on the SoC's own
  backplane (RAX50v2) will need it at a backplane address instead.
- If the kernel keeps userspace off a BAR that a driver claimed, the agent can't map
  it. That has not been tried on the x86 guest's kernel. The configuration space
  (the board's vendor registers, read through sysfs `config`) is the way around it.


## Tests

    cd reverbd
    python3 tests/test_air.py           # PPDUs, masks, clocks, collisions, loss, oracle, socket
    python3 tests/test_spec.py          # bus.txt as boardd takes it, boards, run lines
    python3 tests/test_mailbox.py       # the guest's commands through the board and the air
    python3 tests/test_script.py        # Lua: events at barriers, expectations, sh()
    REVERBD_FW=fw/b43 python3 tests/test_airport.py

`test_airport.py` uses two virtual chips running ucode30_mimo, from b43-fwcutter's output
of wl 6.30.223.271's `wlc_hybrid.o_shipped`, each behind its own airport. One chip sends a
data frame to the other, which acknowledges it, and the sender reports the ACK in its TX
status. On channel 1 the oracle finds that the TX engine ends the data frame 5.6 µs, and
the ACK 1.7 µs, before their PLCP does. The 6 µs signal extension of ERP-OFDM in 2.4 GHz
is not in the TX engine's model.


## Open

- Corerev 40+:
  - The PHY control word's encoding is unknown before corerev 65, so rate and air time
    are too. The air takes the TX engine's end and the requirement of 6 Mb/s. Corerev
    65's TX engine gives its word (encoding in bits 1:0, width in 15:14) and the PPDU
    as the PHY sends it.
  - The R7000's chip has no TX engine model.
  - Corerev 65 transmits frames and A-MPDUs, but its ucode's receive path is modelled
    only up to a frame's classification (b43-tools' interpreter/STATUS.md).
- RX status. The receive engine gets the PHY's RX status words as zeros. A model of them
  from the power at the antenna is still to be derived.
- A-MPDU. Before corerev 65 it is not known whether `sent` holds an A-MPDU's
  delimiters. Corerev 65's holds them, with the HT-SIG's aggregation bit.
- Half duplex is the chip's. The air does not count a receiver's own transmissions
  against its reception.
- Preamble loss. A frame whose preamble is lost reaches the chip with a bad FCS instead
  of not at all. There is no capture effect.
- FullMAC. With `dongled.py --psm 65` the dongle's D11 runs its ucode and sends its
  frames, but dongled has no `--air` and skips the firmware's idle time, which the
  air's clocks cannot follow.
- Speed. With 1 µs stretches an air second takes about a million round trips per node.
  Promises from the chip's next event, made deadlock-free with the frames on their way to
  it, would let idle stretches jump.


## License

`reverbd/` is under the GNU AGPL, version 3 or later (`LICENSE`). `qemu/` stays under the
GNU GPL version 2 (`qemu/COPYING`), as QEMU's devices must be; its files carry their own
notices. `b43-tools/` has its own license.
