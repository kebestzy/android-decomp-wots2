# Android Decomp WOTS2

> **Fork tidak resmi dari [acklavidian/decomp_wots2](https://github.com/acklavidian/decomp_wots2).**
> Seluruh kerja dekompilasi yang membuat game ini bisa berjalan native adalah
> karya pembuat aslinya, **acklavidian** — terima kasih. Fork ini hanya
> menambahkan lapisan Android di atasnya. Tidak ada afiliasi resmi dengan
> pembuat asli, Acquire, atau pemegang hak *Way of the Samurai 2*.

Port Android dari dekompilasi *Way of the Samurai 2* (PS2, 2004): game
berjalan native sebagai program ARM64, bukan emulasi. Renderer OpenGL ES 3
ditulis khusus untuk Android (tanpa shim GL desktop), target perangkat
kelas Snapdragon 680 / Adreno 610, 4 GB RAM, 30 fps.

**Status: BETA.** Sebagian besar sudah terverifikasi di perangkat acuan
(Xiaomi Snapdragon 680, Android 13), tetapi belum semuanya — terutama
cutscene api besar (ladang/hatake) yang perbaikan batching partikelnya
belum terkonfirmasi di perangkat. Anggap build ini untuk pengujian.

## Unduh & install

1. Ambil APK terbaru dari halaman
   [Releases](https://github.com/kebestzy/android-decomp-wots2/releases) fork ini
   (saat ini **Beta 6**, ditandai *pre-release*).
2. Install APK-nya (arm64-v8a, Android 7.0/API 24 ke atas). Build berikutnya
   bisa di-install menimpa; save, setting, dan backup tidak hilang.
3. Buka app, pilih file ISO game **milikmu sendiri** lewat pemilih file.
   App mengekstrak dan memvalidasi isinya di perangkat.

**Tidak ada data game yang disertakan** — tidak di repo ini, tidak di APK.
Kamu harus menyediakan salinan game yang sah milikmu sendiri.

## Fitur port Android

- Renderer native **OpenGL ES 3.x, arm64-v8a saja**, tanpa gl4es/ANGLE/shim.
- Pilihan skala resolusi halus: 1,0× / 1,10× / 1,15× / 1,25× / 1,5× /
  1,75× / 2,0×, bisa diganti saat bermain.
- **Dynamic Resolution Scaling (DRS)** opsional: sinyal ganda (waktu GPU
  dan waktu frame; hitch loading/logic dikecualikan supaya transisi map
  tidak memicu penurunan), turun bertahap dalam ~0,3 detik saat frame
  berat, naik lagi sabar dan prediktif saat ringan, lantai 1,0× supaya
  gambar tidak burik, indikator kecil saat berubah.
- Optimasi Snapdragon 680: mipmapping tekstur 3D & efek, GPU skinning,
  static map mesh cache + supertile merge, instancing quad 2D massal
  (layar transisi hari), batching partikel efek, blend-off untuk geometri
  opaque yang terbukti alpha penuh (early-z), pinning thread game ke
  cluster big-core, statistik performa `[stats]`/`[perf]` di log.
- **Anti-stall loading (Beta 3–4)**: cache model/map persisten antar kunjungan,
  decode karakter paralel, budget ekspansi tekstur per frame, cache file
  arsip terdekompresi + dekompresi cepat, cache sheet sprite terdekode —
  transisi district tidak lagi menumpuk semua loading di satu frame.
- **Headroom GPU (Beta 4)**: present quad menggantikan blit fullscreen,
  blend-off diperluas ke overlay/cut-out yang terbukti alpha penuh,
  budget texel untuk generasi mipmap saat transisi.
- **Stall transisi & fade hitam (Beta 6)**: budget tekstur/mip lebih ketat, cache archive/sheet/map lebih besar supaya transisi tidak reload, dan frame transisi kosong yang dulu kilatan terang sekarang ditahan hitam.
- **Efek hit/kill & GC (Beta 5)**: run partikel efek tidak lagi reset
  state render di antara batch, primitif tak terlihat (alpha nol/
  degenerate/di luar layar) diskip, shader fragment khusus efek, dan
  alokasi Java di hot path dipangkas (poll gamepad tanpa full-scan IPC
  berkala, cache device SDL, accelerometer mati, reuse objek touch/
  toast/rumble) supaya sticky GC tidak mengganggu frame.
- **Touch control ala AetherSX2/PPSSPP**: layout DualShock, tombol aksi
  lingkaran berikon △ ○ ✕ □, D-Pad salib, analog ring + knob, bahu pill,
  editor posisi/ukuran/visibilitas per tombol dengan preset, haptic,
  auto-hide saat gamepad terhubung.
- **Gamepad Bluetooth & USB-OTG** (lewat SDL): mapping default untuk pad
  mode Xbox/DualShock dan sejenisnya, fallback pad generik, remapping
  langsung tanpa restart, rumble. (Android tidak punya API gamepad WiFi
  standar; wireless yang realistis adalah Bluetooth.)
- **Save backup slots** di launcher: 4 slot bernama + slot auto, restore
  otomatis membackup save aktif dulu.
- Launcher & settings berbahasa Indonesia, menu gear di dalam game,
  layar log dengan copy/share/export untuk laporan bug.

## Batasan jujur

- Movie `.PSS` dilewati (belum ada decoder); cutscene in-engine berjalan.
- Belum ada savestate (ditunda) dan frameskip.
- Volume master saja; level editor upstream tidak disertakan di Android.
- Paket tekstur HD format S3TC bisa tampil putih di Adreno (tidak ada
  dukungan S3TC); pakai format lain bila tersedia.
- Performa scene terberat masih bisa turun di bawah 30 fps di 1,25×;
  DRS membantu, bukan sulap.

## Build dari source

Butuh Android SDK + NDK r27, JDK 17, CMake/Ninja, dan SDL2 2.30.9
(taruh source resminya di `third_party/SDL2-2.30.9/`, tidak ikut repo).

```sh
# jalur manual SDK tools (yang dipakai untuk APK rilis fork ini)
tools/android/build_apk.sh            # hasil di build/

# atau proyek Gradle di android/ untuk mesin biasa
cd android && ./gradlew assembleRelease
```

Branch ini (`android-beta`) berisi: perubahan decomp seperlunya untuk
Android di `src/`, app Android di `android/`, skrip build & host-test di
`tools/android/`, dan dokumen rancangan di
[`docs/WOTS_STABLE_RANCANGAN.md`](docs/WOTS_STABLE_RANCANGAN.md).

## Kredit

- **acklavidian** — dekompilasi asli
  [decomp_wots2](https://github.com/acklavidian/decomp_wots2), yang
  membuat port ini mungkin. Dukung dan ikuti proyek aslinya di sana.
- SDL2 oleh tim SDL (zlib license), dipakai untuk windowing/audio/input.
- *Way of the Samurai 2* adalah milik pemegang haknya masing-masing;
  proyek ini tidak berafiliasi dan tidak menyertakan aset game apa pun.
