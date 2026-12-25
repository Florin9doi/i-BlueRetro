# i-BlueRetro

A fork of [BlueRetro](https://github.com/darthcloud/BlueRetro) that emulates the **PlayStation 2 i-mode adaptor
(SCPH-10180)**, so the Japanese PS2 games that went online through an NTT DoCoMo i-mode phone can connect again.

The original i-mode servers are long gone. The ESP32 plugs into a PS2 controller port and acts as the adaptor and the
phone behind it. The game's HTTP requests go over a Bluetooth PAN connection to a PC or phone, which runs a
replacement server for that game. A Bluetooth controller on the same port still works as usual.

```
PS2 ──controller port── ESP32 (i-BlueRetro) ──Bluetooth PAN── PC / phone ── replacement server (:8080)
```

## Supported games

This repository includes a replacement server for each of these games, in [tools/imode/](tools/imode/). They use the
Python standard library only.

| Game | Serial | Server |
| --- | --- | --- |
| Check-i-TV | SCPS-11011 | [checkitv.py](tools/imode/checkitv.py) |
| America Oudan Ultra Quiz | SLPS-25106 | [ultraquiz.py](tools/imode/ultraquiz.py) |
| Shutokou Battle 0 | SLPS-25028 | [shutokou0.py](tools/imode/shutokou0.py) |
| Uchuujin tte Naani? | SLPM-62070 | [uchujin.py](tools/imode/uchujin.py) |
| Gallop Racer 5 | SLPS-25036 | [gallop5.py](tools/imode/gallop5.py) |
| Tamamayu Monogatari 2 | SLPS-25054 | [tamamayu2.py](tools/imode/tamamayu2.py) |
| Neppachi Gold: CR Monster Mansion | SLPS-20212 | [neppachi.py](tools/imode/neppachi.py) |
| Abarenbou Princess | SLPM-65054 | [abarenbou.py](tools/imode/abarenbou.py) |
| Jitsumei Jikkyou Keiba: Dream Classic 2001 Spring / 2001 Autumn / 2002 | SLPS-25021 / 25068 / 25125 | [dreamclassic.py](tools/imode/dreamclassic.py) |

The protocol of each game was worked out from its code and data, because there is no documentation. Each script's
header explains how to use it and its options.

## Quick start (Linux PC)

1. Build and flash the i-mode firmware (see [Build](#build)).
2. Set up the PC as the Bluetooth access point. This creates the bridge `pan0` (10.42.42.1/24) with DHCP:

       sudo tools/pan_nap.py --pair     # the first time, to pair with "i-Mode adapter"
       sudo tools/pan_nap.py            # after that

   The adapter remembers the PC it paired with and connects to it each time it starts.
3. Start the server for your game, for example:

       python3 tools/imode/shutokou0.py serve

   It listens on 0.0.0.0:8080. The adapter sends its requests to the PAN gateway on port 8080.
4. Start the game and choose its i-mode option.

A phone with Bluetooth tethering also works as the access point. In that case, set `CONFIG_BLUERETRO_IMODE_HOST` to
the server's `host:port`.

## Build

Builds with ESP-IDF, the same way as upstream BlueRetro, for hw1 or hw2 boards:

    cp configs/hw1/playstation_imode sdkconfig     # or configs/hw2/playstation_imode
    BR_HW=_hw1 BR_SYS=_playstation_imode idf.py build

The i-mode settings are in menuconfig under "i-mode adaptor":

| Option | Default | Meaning |
| --- | --- | --- |
| `CONFIG_BLUERETRO_IMODE_PORT` | 2 | Controller port kept enabled for the adaptor |
| `CONFIG_BLUERETRO_IMODE_PAN_BDADDR` | empty | Use this access point instead of the paired one |
| `CONFIG_BLUERETRO_IMODE_HOST` | empty | Replacement server; empty means the PAN gateway on port 8080 |

Each game's server URLs are mapped to the replacement server in
[main/imode/imode_redirect.c](main/imode/imode_redirect.c).

The PS1 memory card emulation is turned off in this build. Its 128 KB buffer left too little heap for the HTTP task.
PS2 games use their own memory card.

## Status

- Tested on hw1 with a PS2: pairing from BlueZ 5.85, PAN, DHCP, and Check-i-TV.
- The protocol layers were also tested on a PC against a real game (Neppachi Gold).

For how the emulation works (port protocol, LAPB link, TLP transport, HTTP) and more details on its status, see
[main/imode/README.md](main/imode/README.md).

## Upstream BlueRetro

This fork is based on [BlueRetro](https://github.com/darthcloud/BlueRetro) by Jacques Gagnon, a multiplayer Bluetooth
controller adapter for many retro consoles. Upstream is archived and no longer maintained. The non-i-mode features
remain in this fork as they were upstream. For those features, see the
[upstream wiki](https://github.com/darthcloud/BlueRetro/wiki).

## License

The upstream BlueRetro code keeps its licenses: Apache-2.0 for the software and CERN-OHL-P-2.0 for the hardware. The
code this fork adds is GPL-3.0-or-later, as its SPDX headers state. That covers [main/imode/](main/imode/), [main/bluetooth/pan.c](main/bluetooth/pan.c),
[tools/imode/](tools/imode/) and [tools/pan_nap.py](tools/pan_nap.py).
