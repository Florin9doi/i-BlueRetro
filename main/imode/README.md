# i-mode adaptor (SCPH-10180)

Emulates the PS2 i-mode adaptor. It answers address 41h on whichever controller port the game uses, a Bluetooth
controller on the same port keeps working (01h). Games see the phone
behind it, log in, connect to the gateway and send HTTP requests. The adapter turns them into real HTTP requests to a
replacement server, the original i-mode servers are gone.

## Layers

| File | Role |
| --- | --- |
| `wired/ps_spi.c` | address 41h on the port, calls `imode_isr.c` (core 1, IRAM) |
| `imode_isr.c` | builds each reply from state prepared in advance, queues the command for core 0 |
| `imode_dev.c` | processes the port commands (core 0) |
| `imode_phone.c` | phone messages: login, gateway connection, pings |
| `imode_link.c` | 80h byte blocks, LAPB frames |
| `imode_transport.c` | TLP, carries the HTTP request and the response |
| `imode_http.c` | parses the request, runs it in its own task, builds the response |
| `imode_redirect.c` | URL table, every known game server goes to `{host}` |
| `imode_esp.c` | FreeRTOS glue (`imode_port.h`) |
| `bluetooth/pan.c` | Bluetooth PAN (PANU, BNEP) as an lwIP interface |

A reply is shifted out while the command comes in, so it can't depend on that command: the PS2 always gets the answer
to its previous command, like on the real adaptor. The protocol files only depend on `imode_port.h` and BSD
sockets, so they also build on a PC.

## Network

The adapter connects to a Bluetooth PAN access point (NAP) and gets an address by DHCP. Requests go to
`CONFIG_BLUERETRO_IMODE_HOST`, or if that is empty to the DHCP gateway on port 8080.

- Linux PC: `sudo tools/pan_nap.py` (bridge `pan0` 10.42.42.1/24, dnsmasq, BlueZ NAP, pairing without questions).
  Run the game's server on 10.42.42.1:8080 or 0.0.0.0:8080.
- Pairing, once: `sudo tools/pan_nap.py --pair`, or pair "i-Mode adapter" in the Bluetooth settings of the PC while the
  script runs. BlueRetro is discoverable in this build and accepts connections from anything but peripherals (a VM sent class 0). The one which
  pairs is stored in `/fs/pan_nap.bin`, BlueRetro connects to it after every start. Pairing another one replaces it,
  resetting BlueRetro's saved data removes it. `CONFIG_BLUERETRO_IMODE_PAN_BDADDR` takes its place if it is set.
- A phone with Bluetooth tethering also works as NAP, then set `CONFIG_BLUERETRO_IMODE_HOST` to the server.

## Build

    cp configs/hw1/playstation_imode sdkconfig     # or hw2
    BR_HW=_hw1 BR_SYS=_playstation_imode idf.py build

Settings: menuconfig, "i-mode adaptor". The redirect table is in `imode_redirect.c`.

## Status

- The protocol layers were tested with a real game (Neppachi Gold: login, gateway, 9 requests up to 4.7 KB) by running
  them on a PC with the same reply timing.
- Not tested on hardware: the port timing (commands 14h are 136 bytes at 500 kbit/s), PAN with BlueZ or a phone,
  free heap with Bluetooth controllers connected, a reply of 20 KB (Tamamayu Monogatari 2).
- PAN connection: page, pairing (Just Works, general bonding), encryption, L2CAP PSM 15 with MTU 1691, BNEP setup.
  The adapter retries every 30 s while the NAP can't be reached.
- Pairing from the PC: BlueRetro accepts the connection (stays slave), waits 10 s for the PC to pair (else it
  authenticates itself), starts the encryption 1 s after the link key if the PC didn't, then opens BNEP on the same link.
  Other L2CAP channels from the NAP (SDP) are refused. The periodic inquiry is paused while connecting (paging failed with 0x04 during it).
- Tested on hw1 with a PS2: pairing from BlueZ 5.85, PAN, DHCP, ping up to 1400 bytes, Check-i-TV.
- The PS1 memory card emulation is disabled in this build: its 128 KB buffer left 6 KB of heap, too little for the
  HTTP task. Free heap is about 137 KB with it disabled. PS2 games use their own memory card.
