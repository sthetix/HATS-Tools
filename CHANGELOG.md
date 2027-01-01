# Changelog

## 1.8.2 - Firmware installer hardening

- Firmware installation now always installs the exFAT variant and rejects packages without valid exFAT support.
- The Home button is blocked during firmware installation and restored when the installation ends or fails.
- Firmware installation works in Applet Mode by falling back to HID debug Home button deactivation when applet Home button blocking is unavailable.

## 1.8.1 - Install reliability

- Install no longer reports a failure after the title is already installed.
- Installs keep working when the microSD card is not available.
- Title cache refreshes after install, delete, and forwarder creation.

## 1.8.0 - Erista startup fix and toolchain update

- Build with the current libnx and R-YaTian `iosupport` newlib on top of the official devkitA64 image.
- Update libnxtc for the NACP `lang_data` layout and decompress HOS 21 compressed title data.
- Remove the Erista boost workaround; the updated toolchain fixes the startup crash while keeping CPU boost enabled.
- Public notifications and dialogs now say HATS Tools instead of the upstream project name.

## 1.8.0 - MTP and XCI improvements

- Updated the MTP stack to the newer libhaze fork with a 4 MB USB buffer and no 2 KB slow mode.
- Reworked the MTP install stream with a 4 MB applet / 16 MB application ring buffer.
- Short reads no longer abort as cancelled transfers, and the transport stops blocking after an install finishes.
- XCI installs now read only the secure partition, skip large update partitions in chunks, and validate HFS0 metadata.
- MTP starts immediately when opened from Network Tools; MTP options are available with the Y button.
- RSA header and NPDM verification are now skipped by default, matching USB and gamecard installs.
- DebugEventInfo support is detected at configure time, so the project builds with both older and latest devkitA64 images.

## Fix: `hekate_ipl.ini` hilang saat mode "Replace Atmosphere+Bootloader" / "Replace Atmosphere+Bootloader+Switch"

### Masalah
Pengguna yang memilih install mode `replace_ams_bl` atau `clean` kehilangan
`hekate_ipl.ini` aslinya. Config hekate tidak dipulihkan setelah instalasi.

### Akar masalah
Backup `hekate_ipl.ini` disimpan di dalam `/bootloader`, yaitu folder yang justru
dihapus oleh mode `replace_ams_bl` dan `clean`, lalu restore dijalankan setelah
penghapusan itu (gagal senyap).

Alur lama:
1. NRO `setHekateAutobootPayload()` menyalin `/bootloader/hekate_ipl.ini` ke
   `/bootloader/hekate_ipl.ini.bak` lalu menimpa `hekate_ipl.ini` dengan stub autoboot.
2. Payload `do_install()` menghapus `/bootloader` secara rekursif (termasuk `.bak`).
3. Payload `restore_hekate_ini()` baru membaca `.bak` -> sudah terhapus ->
   return `false` tanpa peringatan.

### Perubahan
Hanya memindahkan lokasi backup keluar dari `/bootloader` ke `/config/hats-tools/`,
folder yang dibuat saat startup NRO dan tidak pernah dihapus oleh mode install mana pun.

1. `payload/source/main.c`
   - `HEKATE_INI_BAK`
     - sebelum: `"sd:/bootloader/hekate_ipl.ini.bak"`
     - sesudah: `"sd:/config/hats-tools/hekate_ipl.ini.bak"`

2. `sphaira/source/utils/utils.cpp`
   - `HEKATE_INI_BAK_PATH`
     - sebelum: `"/bootloader/hekate_ipl.ini.bak"`
     - sesudah: `"/config/hats-tools/hekate_ipl.ini.bak"`

Kedua konstanta ini satu-satunya tempat path `.bak` di-hardcode. Referensi lain di
kedua sisi memakai konstanta tersebut, termasuk `backupHekateIni()`,
`restoreHekateIni()`, `isHekateAutobootActive()` (sisi NRO) dan `restore_hekate_ini()`
(sisi payload), sehingga semuanya otomatis konsisten.

### Sengaja tidak diubah
- `HEKATE_INI_PATH` / `HEKATE_INI` (`/bootloader/hekate_ipl.ini`) tetap, karena file
  aktif memang harus di `/bootloader`.
- `LOCKPICK_PAYLOAD_DIR` (`/bootloader/payloads`) tetap.
- Urutan operasi `do_install()` tetap; tidak perlu diubah setelah path `.bak` keluar
  dari folder yang dihapus.
- Tidak ditambahkan komentar inline pada source.

### Hasil yang diharapkan
Pada mode `replace_ams_bl` dan `clean`, `/bootloader` tetap diganti isi pack, tetapi
`hekate_ipl.ini` asli pengguna dipulihkan dari `.bak` setelah instalasi - sama seperti
perilaku mode `overwrite` dan `replace_ams`.

### Catatan
- Perubahan belum di-build/di-test (tidak diminta).
- Nomor baris dapat bergeser bila file diedit lagi; cari berdasarkan nama konstanta
  (`HEKATE_INI_BAK`, `HEKATE_INI_BAK_PATH`), bukan nomor baris.
- `sphaira/source/manifest.cpp` tidak terkait perbaikan ini.
