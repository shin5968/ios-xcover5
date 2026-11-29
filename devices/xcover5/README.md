# xcover5: Samsung Galaxy XCover5 (SM-G525N)

| | |
| --- | --- |
| SoC | Exynos 850 (`soc/exynos850.toml`): 8 x Cortex-A55, GIC-400, Mali-G52 MP1 |
| Panel | 720 x 1480, S-Boot's framebuffer at 0xfa000000 |
| Storage | eMMC (DesignWare MSHC at 0x12100000); the system's root in USERDATA |
| Verified | nothing of this tree yet: see below |

## What works

Nothing has run from this tree on the phone yet. The same phone boots the system (16.7.16, the reference phone's user
space) to the home screen with the older XCover5 tree (shin5968's, branch `xcover5`):
8 cores, 1 GiB, eMMC root, touch, keys, the RTC, the Mali-G52 through panfrost and a Metal driver,
Wi-Fi (SCSC). `docs/xcover5.md` says which piece of that tree goes where in this one.

## What does not

Sound, camera, cellular, Bluetooth, vibration, brightness (never written for this phone).

## Where the values are from

The BOOT image of G525NKXSFEYL1 (its dtb and dtbo), read on a PC; every address of the old tree was
checked against it.

## Yours to bring

The stock BOOT image (its dtb and the header S-Boot checks), the touch firmware
`vendor/firmware/nt36525_*.bin` and the Wi-Fi firmware `vendor/wifi/mx140.bin` of your own phone's
firmware. Odin flashes the result (BOOT + CACHE in one tar, USERDATA once).
