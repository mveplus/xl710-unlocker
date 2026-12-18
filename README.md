# xl710_unlock

Reports, clears or restores the "Intel-qualified modules only" setting in
the NVM of Intel X710 / XL710 network cards (i40e driver).

With that setting on, the card reads a third-party SFP+/QSFP+ module but
keeps its laser off: `ethtool --module-info` shows `Laser bias current:
0.000 mA` and `Laser output power: -inf dBm`, and the far end sees no light.

## What NVM is

NVM (non-volatile memory) is the card's own flash chip. It holds the
card's firmware and its settings: MAC addresses, PCIe settings and, per
port, a PHY capability block. The card copies a 64 KiB part of it, the
Shadow RAM, into its controller at power-on. A word in each PHY block (the
"MISC" word) has bit `0x0800`; when it is set, the firmware refuses modules
that are not on Intel's qualified list.

This tool reads and writes those words through the i40e driver's NVM
access (`ethtool` ioctl, the same path Intel's NVM update tool uses), then
has the firmware update the checksum and write Shadow RAM back to flash.

The setting is per card, not per port: run it once, on either port.
**An NVM (firmware) update rewrites the block and sets the bit again.**

## Build and test

```shell
make          # builds ./xl710_unlock
make test     # unit tests against a fake NVM + CLI checks; no NIC, no root
make xl710_unlock_static   # static binary to copy to a host
```

## Usage

```shell
# Report only (default). Exit 0 = unlocked, 3 = locked.
sudo ./xl710_unlock enp94s0f0

# Unlock: writes a backup first, shows the change, asks for 'yes'.
sudo ./xl710_unlock -u enp94s0f0

# Put the backed-up values back (re-lock).
sudo ./xl710_unlock -r xl710-backup-enp94s0f0.txt enp94s0f0
```

Reboot (or reload i40e) after a change for the link to come up.

## Checks before and during a write

- The interface must be bound to `i40e` and be an Intel `8086:1572`
  (X710 SFP+) or `8086:1583`/`8086:1584` (XL710 QSFP+). Only `1572` has
  been tested on hardware.
- The NVM pointers must be word offsets inside Shadow RAM, the PHY block
  size must be `0x000d`, and the four MISC words must match apart from the
  lock bit. Anything else is refused as an unknown layout; nothing is
  written.
- A backup of the four MISC words is written (never overwritten) before
  any change.
- Only bit `0x0800` is cleared; every other bit is kept. Words already
  unlocked are not written.
- Each write is read back. If a write, a read-back or the commit fails,
  the words already written are put back and nothing is committed.
- After the commit every word is read again and checked.
- Restore accepts only the MISC words of the card it runs on, and only
  values that differ from the current one in the lock bit.

Exit codes: `0` ok, `1` error (nothing committed), `2` usage, `3` report
only and the card is locked.

## Before you use it

- Take a full NVM dump first if you can: `ethtool -e <if> raw on > nvm.bin`.
- This changes vendor firmware settings; the vendor will not support a
  card changed this way. An Intel-coded optic avoids the need for it.
