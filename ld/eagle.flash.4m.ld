/* Modified by ESP32-Thermostat on 2026-09-28. See THIRD_PARTY_NOTICES.md.
 * Flash Split for 4M chips - Thermostat NVS-aware layout
 *
 * This is a COPY of the stock eagle.flash.4m3m.ld from the ESP8266 Arduino
 * core (tools/sdk/ld). The ONLY change is the filesystem boundary.
 * The MEMORY block, entry point and every other symbol are left untouched,
 * so the bootloader and the built firmware behave exactly as with the
 * stock script.
 *
 * Stock layout (eagle.flash.4m3m.ld):
 *   sketch  @0x40200000 (~1019KB)
 *   empty   @0x402FEFF0 (4KB)
 *   spiffs  @0x40300000 (~3048KB)  <- occupied almost all remaining flash
 *   eeprom  @0x405FB000 (4KB)
 *   rfcal   @0x405FC000 (4KB)
 *   wifi    @0x405FD000 (12KB)
 *
 * New layout:
 *   sketch  @0x40200000 (~1019KB)
 *   empty   @0x402FEFF0 (4KB)      - unused
 *   spiffs  @0x40300000 (2048KB)   - reduced from 3048KB to 2048KB
 *   NVS     @0x40500000 (  32KB)   - 8 x 4096 slots, FREE (see below)
 *   eeprom  @0x405FB000 (4KB)      - stock EEPROM emulation area
 *   rfcal   @0x405FC000 (4KB)      - SDK service data, DO NOT TOUCH
 *   wifi    @0x405FD000 (12KB)     - WiFi PHY/NVS,    DO NOT TOUCH
 *
 * WHY: the stock ESP8266 EEPROM emulation occupies exactly ONE 4096-byte
 * sector, and its commit() does ESP.flashEraseSector() + a full sector
 * rewrite. That means ONE settings save = ONE sector erase, and a sector
 * only survives ~10 000 erases.
 *
 * The wear-levelling journal implemented in src/storage/storage.cpp
 * spreads records over 8 slots and erases a slot only when it becomes
 * full, i.e. once per dozens of records. That reduces Flash wear by
 * roughly two orders of magnitude.
 *
 * SAFETY: storage.cpp validates the NVS range at boot and refuses to
 * write if it overlaps the sketch, the filesystem or the rfcal/wifi
 * service sectors at the end of the flash.
 *
 * NOTE: keep this file ASCII-only. PlatformIO parses it with the default
 * locale encoding, so non-ASCII comments break the build on Windows.
 */

MEMORY
{
  dport0_0_seg :                        org = 0x3FF00000, len = 0x10
  dram0_0_seg :                         org = 0x3FFE8000, len = 0x14000
  irom0_0_seg :                         org = 0x40201010, len = 0xfeff0
}

PROVIDE ( _FS_start = 0x40300000 );
PROVIDE ( _FS_end = 0x40500000 );
PROVIDE ( _FS_page = 0x100 );
PROVIDE ( _FS_block = 0x2000 );
PROVIDE ( _EEPROM_start = 0x405fb000 );
/* The following symbols are DEPRECATED and will be REMOVED in a future release */
PROVIDE ( _SPIFFS_start = 0x40300000 );
PROVIDE ( _SPIFFS_end = 0x40500000 );
PROVIDE ( _SPIFFS_page = 0x100 );
PROVIDE ( _SPIFFS_block = 0x2000 );

INCLUDE "local.eagle.app.v6.common.ld"
