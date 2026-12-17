# Android Decomp WOTS2

> **Fork tidak resmi dari [acklavidian/decomp_wots2](https://github.com/acklavidian/decomp_wots2).**
> Seluruh kerja dekompilasi yang membuat game ini bisa berjalan native adalah
> karya pembuat aslinya, **acklavidian** — terima kasih. Fork ini hanya
> menambahkan lapisan Android di atasnya. Tidak ada afiliasi resmi dengan
> pembuat asli, Acquire, atau pemegang hak *Way of the Samurai 2*.

Port Android dari dekompilasi *Way of the Samurai 2* (PS2, 2004): game
berjalan native sebagai program ARM64, bukan emulasi. Renderer OpenGL ES 3
ditulis khusus untuk Android (tanpa shim GL desktop), dioptimalkan untuk
perangkat kelas Snapdragon 680 / Adreno 610 dengan RAM 4 GB.

**Status: 1.0 (rilis stabil).** Diuji di perangkat acuan Xiaomi
2201117TY (Snapdragon 680, Android 13). Nama aplikasi di launcher adalah
**WOTS2**.

## Unduh & install

1. Ambil **WOTS2 1.0** dari halaman
   [Releases](https://github.com/kebestzy/android-decomp-wots2/releases).
2. Install APK-nya (arm64-v8a, Android 7.0/API 24 ke atas). Build
   berikutnya bisa di-install menimpa; save, setting, backup, dan tata
   letak tombol tidak hilang.
3. Buka app, lalu pilih file ISO game **milikmu sendiri** lewat pemilih
   file. App mengekstrak dan memvalidasi isinya di perangkat.

**Tidak ada data game yang disertakan** — tidak di repo ini, tidak di APK.
Kamu harus menyediakan salinan game yang sah milikmu sendiri.

APK rilis 1.0:

- File: `WOTS2-1.0.apk` (5.535.787 byte, versionName `1.0`,
  versionCode 26)
- SHA256: `2d9b7e824aea7d16ac0865cd8a4b0682f26235a3896625d49ad6b2719791afeb`

## Fitur

- Renderer native **OpenGL ES 3.x, arm64-v8a saja**, tanpa
  gl4es/ANGLE/shim GL desktop.
- Skala resolusi halus **1,0× / 1,10× / 1,15× / 1,25× / 1,5× / 1,75× /
  2,0×**, bisa diganti saat bermain.
- **Dynamic Resolution Scaling (DRS)** opsional dengan indikator di bawah
  toggle-nya: turun bertahap saat GPU/frame berat, naik lagi saat ringan,
  lantai 1,0× supaya gambar tidak terlalu burik. Resolusi tetap juga bisa
  dipakai kalau perangkatmu sanggup.
- Target **30 FPS**, plus opsi **60 FPS** (interpolasi) untuk scene dan
  resolusi yang sanggup menanggungnya.
- Optimasi Snapdragon 680: mipmapping tekstur 3D & efek, GPU skinning,
  static map mesh cache + supertile merge, instancing quad 2D massal,
  batching partikel efek, blend-off untuk geometri yang terbukti alpha
  penuh, cache model/map/arsip/sheet untuk mengurangi stall transisi,
  budget tekstur/mipmap per frame, dan fade transisi cutscene hitam
  (bukan kilatan terang).
- **Touch control ala emulator**: layout DualShock (△ ○ ✕ □, D-Pad,
  analog, L1/L2/R1/R2, L3/R3, SELECT/START), editor tata letak panel
  kecil untuk geser/ukuran/tampil-sembunyi per tombol, preset
  Standar/Ringkas, reset ke tata letak bawaan, transparansi tombol yang
  benar-benar bekerja, dan gear pengaturan kotak kecil yang bisa
  dipindah atau disembunyikan sepenuhnya.
- **Swipe Back** dari tepi layar membuka pengaturan di dalam game;
  swipe lagi menutupnya. Back tidak melempar pemain langsung ke launcher.
- **Saat pengaturan dibuka: Jeda game / Tetap jalan** — pilih game dan
  musik berhenti total selama panel/editor terbuka, atau tetap berjalan
  di belakangnya.
- **Gamepad Bluetooth & USB-OTG** lewat SDL, termasuk remapping langsung
  dan rumble. Android tidak punya API gamepad WiFi standar; wireless yang
  realistis adalah Bluetooth atau dongle 2,4 GHz lewat USB-OTG.
- **Save backup slots** di launcher: 4 slot bernama + slot auto; restore
  otomatis membackup save aktif terlebih dahulu. Ini backup memory-card,
  bukan savestate di tengah scene.
- Antarmuka minimalis **Bahasa Indonesia / English**; bahasa dipilih di
  launcher. Menu Tentang hanya berisi versi aplikasi dan log untuk
  laporan bug.

## Batasan jujur

- Movie `.PSS` dilewati (belum ada decoder); cutscene in-engine berjalan.
- Belum ada savestate dan frameskip. Save backup mengikuti titik save
  game terakhir, bukan posisi persis saat ini.
- Transisi pindah tempat pertama kali masih bisa terasa freeze sesaat
  saat aset dimuat; cache membantu kunjungan berikutnya, tetapi tidak
  ada jaminan bebas stall di semua scene.
- Volume master saja; level editor upstream tidak disertakan di Android.
- Paket tekstur HD format S3TC bisa tampil putih di Adreno karena tidak
  ada dukungan S3TC; pakai format lain bila tersedia.
- Scene terberat tetap bisa turun di bawah target pada resolusi tinggi.
  DRS membantu menjaga frame, bukan sulap.

## Build dari source

Butuh Android SDK + NDK r27, JDK 17, CMake/Ninja, dan SDL2 2.30.9
(taruh source resminya di `third_party/SDL2-2.30.9/`, tidak ikut repo).

```sh
# jalur manual SDK tools (yang dipakai untuk APK rilis fork ini)
tools/android/build_apk.sh            # hasil di build/

# atau proyek Gradle di android/ untuk mesin biasa
cd android && ./gradlew assembleRelease
```

Branch `android-beta` berisi perubahan decomp seperlunya untuk Android
di `src/`, app Android di `android/`, skrip build & host-test di
`tools/android/`, dan dokumen rancangan di
[`docs/WOTS_STABLE_RANCANGAN.md`](docs/WOTS_STABLE_RANCANGAN.md).

## Kredit

- **acklavidian** — dekompilasi asli
  [decomp_wots2](https://github.com/acklavidian/decomp_wots2), yang
  membuat port ini mungkin. Dukung dan ikuti proyek aslinya di sana.
- SDL2 oleh tim SDL (zlib license), dipakai untuk windowing/audio/input.
- *Way of the Samurai 2* adalah milik pemegang haknya masing-masing;
  proyek ini tidak berafiliasi dan tidak menyertakan aset game apa pun.
