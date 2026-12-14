# WOTS Stable — Rancangan WOTS2 Android Berikutnya

**Status:** terimplementasi sebagai **Beta 1** (2026-12-14, full build atas perintah user; label Beta karena api sawah/hatake belum terverifikasi HP). Fase 1-8 status beta, belum terverifikasi HP kecuali yang dicatat di BUILD_REPORT. Disusun 2026-12-14 dari audit kode
(0.10) + data log sesi HP user (`logs/user-0.5..0.8-log.txt`, `BUILD_REPORT.md`).
**Perangkat acuan:** Xiaomi 2201117TY, Snapdragon 680 (4×A73 cpu4–7 + 4×A53),
Adreno 610, 4 GB RAM, Android 13. Target: fixed 1,1×–1,25× stabil 30 fps.

## Keputusan user yang menjadi dasar rancangan ini

1. **Backup slots adalah fitur save yang diinginkan.** Savestate **ditunda** —
   tidak menulis kode besar untuk itu sekarang.
2. **Full audit code + logic**, terutama framedrop kecil seperti gerbang
   magistrate (bugyosyo).
3. **DRS bereaksi cepat:** fps turun → resolusi turun bertahap; sudah ringan →
   naik lagi. Tangga halus keputusan user: **1,0 / 1,10 / 1,15 / 1,25 / 1,5 /
   1,75 / 2,0**.
4. **Rombak UI/UX** agar profesional dan tidak berantakan.
5. **Touch control ala AetherSX2.**
6. **Gamepad wireless + USB** (lihat §6: realistisnya Bluetooth + USB-OTG).

Yang **tidak** dikerjakan: savestate, debug warp (sudah dihapus di 0.10, jangan
dihidupkan lagi), perubahan logic `src/game`.

---

## 1. Keadaan sekarang (0.10)

### Sudah terverifikasi di HP user

| Perbaikan | Bukti log |
|---|---|
| Mipmap tekstur 3D (0.5) | Fixed 1,25× DRS mati: gameplay fps med 30,0, p25 29,8, gpu med 22,4 ms (sebelumnya ~49 ms) |
| EyeCatch instancing (0.6-claude) | `inst=3072->1`, fps 30,0, play 1,3 ms, gpu 8,7 ms (sebelumnya fps 3,2–4,6, play 206–305 ms) |
| Supertile map merge 16u→32u (0.7) | Bugyosyo terkendali: fpsMin 26,5/27,7 di sesi 0.7 (dulu 13–17) |
| Perf log per map (0.7) | `[perf] summary` langsung menunjuk map terburuk tanpa sisir manual |
| Backup slots (0.9) | 4 slot bernama + auto, restore auto-backup dulu; user menyatakan ini yang dia mau |
| Boot/lifecycle | Proses `:game` terpisah, guest region reservasi aman, exit bersih |

### Belum terverifikasi / masih terbuka

- **Api hatake (fx batching 0.8):** save user sudah lewat cutscene Genan;
  sesi 0.8 efek terbesar hanya `fx=6->3`. Fix-nya ada di kode, belum terbukti
  di api besar. Verifikasi menunggu api besar lain / backup sebelum cutscene.
- **Window terburuk bugyosyo:** median 30 fps, tapi window terburuk
  19,7–27,7 fps (19,7 itu hitch logic transisi; drop GPU gerbang ~27,7).
  Dibedah di §2.4.
- **Hitch loading:** logic melonjak 31–173 ms sekali saat transisi map
  (spawn NPC + upload tekstur + build batch). Bukan GC Java — thread game
  native.
- **Gamepad:** jalur SDL sudah tersambung penuh di kode (§6), belum pernah
  diuji dengan perangkat fisik di HP user, dan tidak punya UI sama sekali.

---

## 2. Full audit code + logic

### 2.1 Peta arsitektur

```
src/game/      dekompilasi logic game (JANGAN diubah) — scene, NPC, script, event
src/native/    HLE + model/sprite/texture-pack/editor (model.cpp 1.140, hle.cpp 1.840)
src/hal/       gs.cpp renderer GLES3 (5.078), pad.cpp DualShock (337), spu2.cpp audio (367)
android/       glue JNI (android_glue.cpp 774) + app Java programmatic (MainActivity,
               GameActivity, SettingsDialog, TouchOverlayView, LogsActivity, SaveBackup)
SDL2 2.30.9    window/input/audio; Java controller manager ikut ter-compile
```

Alur frame: game logic **merekam** command list (`Frame{cmds,v2,v3,skins}` di
`gs.cpp`, Op = Draw2D/DrawDepth/Mesh/Blend/…) → `end_frame()` → `play()`
mengeksekusi ke GL → blit ke `s_lastFbo` → `present()` blit ke window + swap →
pacing `wait_until`. Konsekuensi penting: angka `logic` di `[stats]` memuat
game logic **+ recording + upload pertama** (build batch, pose skin, tekstur
lazy), bukan logic murni.

Batching yang sudah ada dan bekerja: 2D run konsekutif + instancing run ≥64
quad, fx DrawDepth run se-texture/se-blend, map static cache key
`(tex,bias,tile,overlay)`, GPU skinning UBO 56 matriks. Urutan gambar tidak
pernah di-sort — benar, karena urutan 2D/transparan adalah layering.

### 2.2 Temuan render (`gs.cpp`, `model.cpp`)

1. **Blend tidak pernah dimatikan untuk draw opaque** dan fragment shader 3D
   selalu punya `discard` (alpha-ref 0,5 hardcoded). Kombinasi blend+discard
   membunuh early-z/HSR di GPU tile-based Adreno → overdraw membayar biaya
   fragment penuh. Ini temuan struktural terpenting untuk framedrop sisa.
   Perbaikan butuh bukti vertex alpha aman diabaikan untuk kategori opaque —
   belum terbukti, jadi ini pekerjaan audit + A/B, bukan ubah membabi buta.
2. **Dua blit full-screen per frame tanpa syarat:** salinan ke `s_lastFbo`
   (padahal `read_frame` jarang dipakai) + present ke window. Keduanya masuk
   angka `gpu`. DRS menurunkan FBO tapi tidak menurunkan blit tujuan window.
3. **Cutout digambar dua kali** (pass opaque + fringe blended, fix
   pale-outline — load-bearing, jangan dicabut). Statistik menghitungnya dua
   kali juga, jadi `draws`/`verts`/`mapcat cut` bukan hitungan GL murni.
4. **Culling hanya untuk Mesh** (AABB vs frustum + fog). Box batch static =
   union semua vertex batch; tile key diambil dari **vertex pertama strip
   saja** (`model.cpp`), encoding `tileX*4096+tileZ` tidak injektif untuk
   koordinat negatif. Strip panjang lintas-tile → box membentang jauh →
   culling melemah. Relevan langsung ke bugyosyo.
5. **Pointer `Cmd.src` bisa dangling:** menunjuk vertex milik
   `fixedBatches`/`g_skinModels`; `g_skinModels.clear()` (>256 model) dan
   rebuild `fixedBatches` bisa terjadi di tengah recording frame yang sama.
   Risiko sesi panjang/transisi map.
6. **`fixedBatches` tidak diinvalidasi saat sheet tekstur berganti** (hanya
   saat generation texture-pack berubah / `Model::release()`). Batch menyimpan
   GL texture id lama → potensi draw hitam.
7. **Mipmap budget bocor:** budget 24 generasi/picture dikurangi sebelum cek
   ukuran tekstur, jadi tekstur kecil menghabiskan budget dan tekstur besar
   bisa menunggu. Anisotropi tidak pernah diset (1×). Tekstur compressed
   (texture pack) tidak masuk akuntansi `s_texBytes`/cutout.
8. **State caching parsial:** `glDepthFunc`, viewport, uniform per batch tidak
   di-cache. Wrap tekstur bocor antar-jalur (Mesh REPEAT, fx CLAMP, 2D tidak
   menyet). AlphaRef rekaman hanya memengaruhi program 2D.
9. **Recording membengkak state op:** `Model::draw` mendorong `Bias`+`Overlay`
   untuk setiap batch (3 cmd per mesh) walau state tidak berubah.
10. **Akuntansi tekstur tidak akurat:** realloc FBO tidak memperbarui
    `s_texBytes`, grab/target tidak dihitung, `s_texLargest` tidak pernah
    turun. Angka `tex=…MB` hanya indikatif.
11. ~1.300 baris lighting/shadow/AO/bloom/post ter-compile selalu walau
    default Android lighting off; jalur klasik `uKind==0` early-out tapi
    `ground_warp`/`bump_light` tetap ada di program.
12. Kode mati/stub: voice SPU2 + RAM 2 MB ditulis tak dibaca, `axis_byte` di
    `pad.cpp`, ±24 getenv kill-switch yang tidak bisa diset dari Android
    (termasuk `WOTS2_MAP_TILE`/`NO_CULL` yang justru dibutuhkan untuk
    eksperimen A/B di HP — perlu jalur settings/debug).

### 2.3 Temuan logic, audio, lifecycle, logging

- **Alokasi jalur panas HLE:** `GsDevice_DrawPrim` membuat `std::vector`
  tiap call; `GsDevice_UploadTextures` `new Sheet` tidak pernah dibebaskan
  (leak per upload). Blend GS tak dikenal → printf `[stub]` **setiap kali**,
  potensi spam log + biaya I/O.
- **Tidak ada frameskip.** Frame lewat budget menggeser pacing; vsync
  mengkuantisasi gpu 34 ms ke refresh berikutnya. Ini keputusan yang
  dipertahankan (logic selalu jalan penuh), tapi harus disadari saat membaca
  angka fps.
- **Audio (`spu2.cpp`):** `decode_next` mengalokasi (`pcm.assign`) di dalam
  audio callback — pelanggaran realtime, risiko crackle. Stream yang ended
  tidak bunyi lagi bila di-start tanpa reopen. One-shot SE penuh dibuang
  diam-diam; pointer PCM milik pemanggil (risiko use-after-free bila bank
  dimuat ulang). Resample nearest-neighbor. Buffer 2048 sample ≈ latensi
  43 ms.
- **Data race settings:** `nativeApplySettings` (UI thread) menulis
  `g_settings` non-atomik; `frame_hook` (game thread, via pad poll di tengah
  recording) membaca dan menerapkan panggilan GL (`set_video`, bind tekstur)
  **di tengah recording**, bukan di batas frame. Ini juga akar DRS terasa
  lambat (§3).
- **Lifecycle sudah benar dan jangan diutak-atik:** proses `:game`, reservasi
  guest `MAP_FIXED_NOREPLACE`, `killProcess` saat destroy, pinning cpu4–7
  terverifikasi readback. ADPF ditolak HAL MIUI — tertutup, jangan dikejar.
- **Semantik `[stats]` yang wajib diketahui:** `fps` = pictures/detik,
  penyebut draws/verts = frames (mode 60 fps interpolasi draws terhitung
  ~2×); `gpu` mencakup play + dua blit tapi bukan tunggu swap; `swap`
  mencakup idle vsync; **`logic+play+swap` tidak boleh dijumlahkan** jadi
  frame time. `[perf]` summary kumulatif per proses, otoritatif dibanding
  atribusi map eksternal.

### 2.4 Bedah gerbang magistrate (bugyosyo)

Angka kunci dari log:

- `[mapmerge]` map 9: `batches16=742 batches=562 tex=120 bias=9 tiles=10
  verts=55479 overlay=0`. Dimensi dominan = **tekstur (120) × tile (10)**;
  supertile sudah memangkas 742→562 (−24%).
- Summary 0.8: 41 window, fpsMin 19,7 / fpsMed 30,0, gpuMed 23,9 /
  gpuMax 34,0 ms, mapDrawsMax 495, hanya 3 slow window.
- Window GPU terburuk (di gerbang, sudah turun ke 1,10×): fps 27,7,
  draws 629, **map 495, culled hanya 120**, verts 72.753, logic 1,7 ms,
  play 5,9 ms, gpu 34,0 ms, mapcat op 412 cut 41 **bl 0**, buf 10 upload.
- Median: map ~230, culled ~540, gpu ~22–24 ms. Korelasi gpu vs mapDraws
  +0,79, vs culled −0,80, vs logic −0,02.
- Window fps 19,7 **bukan** GPU: logic 20,3 ms tepat setelah load + spawn.
  Itu hitch transisi, jangan dicampur.

**Hipotesis terurut bukti:**

1. **Sudut pandang gerbang mengekspos hampir seluruh map; culling nyaris
   mati di sana.** 495 dari 562 batch lolos (88%), culled 102–120 vs median
   ~540. Penyebab struktural: tile key dari vertex pertama strip + box union
   yang membentang + supertile 32u memperbesar box. Median 30 karena sudut
   pandang lain meng-cull separuh map; di gerbang tidak.
2. **Biaya per-draw + ganti tekstur pada batch kecil.** 412 draw opaque
   rata-rata ~107 vertex, 120 tekstur berbeda. Vertex total kecil (~24k
   segitiga); yang besar jumlah draw dan pergantian state. CPU bukan
   tersangka utama (logic+play 7,6 ms), tapi play ~9 µs/draw menyumbang.
3. **Overdraw fragment tanpa early-z** (blend+discard selalu, §2.2.1, tanpa
   sort front-to-back/occlusion). Gerbang = atap+dinding+pagar berlapis.
   Kategori blended/deferred **bukan** penyebab di map ini (bl=0).
4. **Texture cache/minifikasi residual:** 120 tekstur, resident ~54 MB,
   mipmap cap level 4, aniso 1×, permukaan grazing. Belum terpisah dari
   hipotesis 2–3 oleh data yang ada.
5. **Biaya tetap present + kuantisasi vsync** (dua blit full-screen).
6. **Hitch transisi/spawn** menjelaskan window terburuk fps, bukan drop
   sustained gerbang.
7. Termal/DVFS tidak bisa dinilai — tidak ada log clock/temperatur.

**Counter yang perlu ditambah untuk membuktikan (fase 1 §7):** histogram
gpu/frame-interval per window (p50/p95/max, missed-vsync), timer GPU per fase
(map opaque / cutout pass / fringe / skin / 2D / fx / blit), proxy overdraw,
batch terlihat vs total + alasan cull, texture/program switch per frame,
konteks slow window (posisi/arah kamera, resolusi efektif, cache miss).
Plus jalur set kill-switch A/B dari settings (`MAP_TILE`, `NO_CULL`).

**Lever perbaikan kandidat (urut risiko rendah→tinggi):** perbaiki tile key
(semua vertex strip / split strip lintas tile) dan encoding tile; grouped
multi-draw per tekstur untuk batch opaque; matikan blend + discard hanya
untuk kategori yang terbukti alpha-nya aman; lewati blit `s_lastFbo` bila
tidak ada yang membaca; anisotropi 2–4× untuk tekstur map (ukur biayanya).
Reorder lintas texture/bias **tetap ditolak** tanpa bukti identik gambar
(bias = urutan coplanar polygon-offset; alpha discard+blend).

---

## 3. Rancangan DRS baru (reaksi cepat)

### Kondisi sekarang (dari kode, `frame_hook()` di `android_glue.cpp`)

Opt-in, ceiling = pilihan user, floor 1,0×, tangga
`{0,75; 1,0; 1,1; 1,25; 1,5; 1,75; 2,0; 2,5}`. Turun bila EMA gpu
(alpha 0,08) >33 ms sustained **3 dtk** gameplay (draws ≥300) + cooldown
6 dtk; naik bila EMA <24 ms sustained **8 dtk** + cooldown 6 dtk. Keputusan
diambil di pad poll, di tengah recording.

Akibatnya terukur di log: 15 event DRS sesi 0.7+0.8, pola osilasi
1,25↔1,10 berulang. Reaksi minimum ~4 dtk (EMA 0,4–0,9 dtk + sustained
3 dtk), langkah kedua bisa menunggu ~9 dtk lagi. Untuk drop posisional
seperti gerbang magistrate, itu terasa sebagai "beberapa detik framedrop
dulu baru turun". Osilasi terjadi karena ambang naik absolut (<24 ms di
1,10× memprediksi ~31 ms di 1,25× — mepet budget 33,3 ms).

### Rancangan sesuai mau user

Prinsip: **turun cepat, naik sabar dan prediktif.** Tangga resolusi banyak
langkah halus sesuai keputusan user 2026-12-14: **1,0 / 1,10 / 1,15 / 1,25 /
1,5 / 1,75 / 2,0**; ceiling = pilihan user; DRS tetap opt-in (default mati;
pilihan user yang sudah menyala dipertahankan). Langkah halus di kisaran
1,0–1,25 membuat penurunan resolusi nyaris tidak terasa visual, dengan
konsekuensi DRS mungkin perlu beberapa langkah untuk kasus berat (ditangani
turun darurat dua langkah di bawah).

| Parameter | Usulan | Justifikasi |
|---|---|---|
| Sinyal | EMA gpu cepat (alpha 0,25, ~4 frame) **dan** missed-deadline count (frame interval >40 ms / gpu frame >33,3 ms) | GPU saja melewatkan drop karena logic; fps saja tidak membedakan sebab |
| Turun | EMA cepat >31–32 ms **atau** ≥3 dari 5 frame melewati deadline, sustained 0,25–0,5 dtk, satu langkah, cooldown turun 1,0–1,5 dtk | Ambang di bawah 33 memberi headroom present/swap yang tidak ikut menyusut |
| Turun darurat | EMA >45 ms atau fps <20 sustained 0,5 dtk → turun **dua** langkah | Kasus api hatake 60 ms: satu langkah tidak cukup, menunggu cooldown itu menyiksa |
| Naik | EMA <23 ms sustained 4 dtk gameplay, cooldown naik 5 dtk, satu langkah, **hanya bila prediksi** `gpu × (langkah berikut/langkah ini)² < 28 ms` | Histeresis berbasis rasio piksel membunuh osilasi 1,25↔1,10 yang terbukti di log |
| Gate gameplay | draws ≥300 dipertahankan, **ditambah** recorded cmd/verts/fxCmds | Setelah fx batching, api 460 partikel terbaca ~1 draw — gate lama bisa menolak DRS justru saat beban fx tinggi |
| Pengecualian | 1 dtk pertama setelah ganti map/settings; window logic >15 ms | Hitch loading bukan alasan menurunkan resolusi |
| Floor | 1,0× | Di bawah itu burik (keluhan user di 0.4 pada 0,75×). UI memperingatkan bila ceiling = 1,0× (DRS tidak punya ruang turun) |
| Penerapan | Keputusan + apply di **awal `end_frame`** sebelum `size_frame`, bukan pad poll | Menghilangkan GL call di tengah recording + data race settings |
| Skala fps | Budget = 1000/fps target; mode 60 interpolasi dinilai terhadap 16,7 ms/picture | Kalau tidak, DRS salah baca di mode 60 |

**Tangga resolusi (keputusan user 2026-12-14):** banyak langkah halus seperti
dulu — **1,0 / 1,10 / 1,15 / 1,25 / 1,5 / 1,75 / 2,0** — dipakai sama di UI
dan DRS, tidak ada langkah internal tersembunyi. 0,75× dibuang dari tangga
(burik, floor sudah 1,0×) dan 2,5× dibuang (di luar kebutuhan SD680).
Setting lama user (1,25×) tidak berubah makna; migrasi `resIndex` lama
dibersihkan sekalian.

**Indikator:** toast/chip kecil non-intrusif "Resolusi 1,10× (DRS)" yang
memudar, bisa dimatikan di settings. Tanpa indikator, user mengira gambar
berubah sendiri karena bug.

**Risiko yang diakui:** perubahan resolusi di tengah combat terasa (mitigasi:
turun cepat tapi satu langkah, naik sabar); realloc FBO di `size_frame`
(`glTexImage2D` ulang ~2,7 MB/buffer di 1,25×, potensi sinkronisasi driver)
belum terukur — fase 1 menambah timer realloc + log `[drs]` (EMA, fps window,
draws, dari→ke). Bila realloc terbukti mahal, opsi lanjutan: prealokasi FBO
di ceiling + render sub-rect viewport/scissor (menyentuh present/grab/UV,
audit tersendiri, bukan fase awal).

---

## 4. Rancangan UI/UX rombak total

### Diagnosis UI sekarang

100% programmatic views, tanpa `res/layout/`, tanpa design system: `dp()`
disalin di 4 file, warna hardcoded tersebar (emas `0xFFC8A24A`), versi
ditulis di 5 tempat (`strings.xml` masih "WOTS2 Android 0.4" basi). Launcher
(`MainActivity` 550 baris): 8 tombol sejajar bobot visual sama — PLAY, Logs,
dan tombol destruktif "Hapus data game" tampil identik; tidak ada hierarki,
tidak ada state-based UI. Info device/settings diulang tiga tempat dengan
format beda. Settings satu dialog daftar panjang tanpa live preview; tombol
"Edit posisi tombol" tidak menutup dialognya sendiri (edit mode aktif di
belakang dialog). Game **tidak pause** saat dialog/edit terbuka. Logs
top-level sejajar PLAY. Persistensi tiga lapis (SharedPreferences +
`settings_all.properties` + `settings.txt`) dengan celah nyata: posisi layout
touch hanya di SharedPreferences per-proses, bisa tertimpa `save()` launcher
yang map-nya basi.

### Pendekatan implementasi (keputusan)

Build nyata adalah `tools/build_apk.sh` manual (cmake → aapt2 → javac → d8),
tanpa dependensi AndroidX, Gradle daemon tidak jalan di VM ini.

- **Compose: ditolak.** Butuh Kotlin + belasan AAR + Gradle; mem-vendor manual
  adalah proyek tersendiri.
- **Material Components/AppCompat: ditolak** dengan alasan sama. Tema platform
  Material + drawable sendiri cukup profesional.
- **Dipilih: hybrid** — XML layout + styles/drawables untuk shell statis
  (launcher, logs; aapt2 sudah men-generate `R.java`, hanya belum dipakai),
  satu builder programmatic bersama (`Ui` helper: satu `dp()`, palet warna,
  komponen tombol/kartu/header/baris-setting) untuk yang dinamis (daftar
  setting, slot backup, overlay). Inti rombaknya adalah **satu design
  system**, bukan XML vs programmatic.
- **Satu file persistensi** (properties/JSON tunggal termasuk layout touch),
  menggantikan tiga lapis; `settings.txt` subset native diturunkan darinya.
- Bahasa UI: Indonesia konsisten. Satu sumber versi (build script →
  manifest/strings/banner/log header).

### Wireframe per layar

**Launcher — dua state:**

```
[Belum ada ISO]                      [ISO siap]
┌──────────────────────────┐         ┌──────────────────────────┐
│ WOTS2 Android            │         │ WOTS2 Android   v0.10    │
│ Way of the Samurai 2     │         │ ● Data game siap         │
│                          │         │ ┌──────────────────────┐ │
│ Langkah 1: pilih ISO     │         │ │      ▶  MAIN         │ │
│ [ Pilih ISO game… ]      │         │ └──────────────────────┘ │
│ (ekstrak otomatis,       │         │ 1,25× · 30 fps · DRS on  │
│  ISO asli tidak diubah)  │         │ [Pengaturan] [Save &     │
│                          │         │  Backup]                 │
└──────────────────────────┘         │ Lanjutan: Log · Ekspor/  │
                                     │ Impor save · Hapus data  │
                                     └──────────────────────────┘
```

Satu CTA dominan; status ringkas satu baris (bukan dump path absolut);
operasi save digabung satu pintu; destruktif dipisah + konfirmasi berlapis;
portrait untuk launcher/logs (landscape hanya game).

**Pengaturan — sub-halaman per kelompok** (sama di launcher & gear in-game;
yang hanya in-game ditandai):

- **Grafis & Performa:** resolusi (1,0/1,10/1,15/1,25/1,5/1,75/2,0), DRS on/off +
  indikator DRS, target fps 30/60, widescreen, mipmap tekstur, lighting
  modern (ditandai eksperimental), overlay FPS.
- **Audio:** volume master, getaran (HP + gamepad terpisah, §6).
- **Kontrol:** mode kiri (stick/D-Pad/keduanya), kamera (stick kanan/swipe),
  opacity + ukuran touch **dengan live preview**, edit layout, reset layout,
  deadzone/sensitivitas, gamepad (status terhubung, remapping, §6).
- **Save & Backup:** slot backup (4 + auto, nama/tanggal/ukuran), ekspor/
  impor zip, info save. Ini rumah tunggal semua operasi save.
- **Lanjutan/Diagnostik:** logs (refresh/copy/share/export/clear), info
  perangkat & versi, hapus data ekstrak (destruktif, terpisah).

**Gear in-game:** membuka Pengaturan yang sama; **game pause** selama menu/
edit layout terbuka (perubahan perilaku — keputusan user §8, karena pause di
tengah combat mengubah rasa; AetherSX2 mem-pause). Tombol "Keluar dari game"
hanya in-game. Edit layout menutup dialog dan masuk editor (§5).

**Logs:** layar diagnostik monospace seperti sekarang, versi dari satu
sumber, header ringkas. Fungsinya alat laporan — tidak perlu cantik, perlu
jelas.

Yang dibuang/digabung: 8 tombol sejajar → hierarki di atas; tiga tombol save
→ satu seksi; status dump tiga tempat → satu komponen; dialog backup
bertumpuk → satu layar slot; hint dinding teks → bantuan kontekstual singkat
per layar.

---

## 5. Touch control ala AetherSX2

### Fondasi sekarang (`TouchOverlayView.java`, 385 baris) — dipertahankan

Sudah lebih maju dari overlay statis: layout DualShock (L2/L1, R2/R1, diamond
△○✕□ posisi asli, SELECT/START, L3/R3), multi-touch benar per pointerId,
hit area radius×1,25 min 48dp, nearest-wins, deadzone 0,14 + rescale +
circle-to-square, sticky stick, editor drag per tombol (posisi persen),
ukuran global 70–160%, opacity global 10–100%, reset posisi. State dikirim
`NativeBridge.nativeSetTouch(mask,lx,ly,rx,ry)` → `hal::pad::set_touch()`.

### Gap vs AetherSX2 → rancangan

| Gap sekarang | Rancangan |
|---|---|
| Stick kiri **atau** D-Pad eksklusif; stick kanan **atau** swipe eksklusif | Keduanya bisa tampil bersamaan; visibilitas per kontrol yang menentukan |
| Tombol extra semua-atau-tidak (`extraButtons`) | Visibilitas **per tombol** |
| Editor hanya drag; bisa drag keluar layar dan tombol hilang; save disk tiap `ACTION_MOVE` | Clamp ke layar, snap grid halus, ukuran/opacity per tombol, simpan saat jari lepas, undo satu langkah, preset (DualShock standar / ringkas / FPS-swipe) + slot profil pengguna, import/export layout (file) |
| Jari terikat kontrol saat `ACTION_DOWN`; geser ✕→○ tidak memindah tekanan | **Rollover/slide:** tekanan mengikuti jari yang bergeser antar tombol |
| Tidak ada combo/turbo | Tombol combo kustom (mis. L1+R1 satu tombol), turbo opsional per tombol |
| Deadzone/sensitivitas hardcode 0,14; tanpa invert | Slider deadzone + sensitivitas stick, invert kamera Y |
| Tanpa haptic tekan | Haptic ringan saat tombol ditekan (bisa dimatikan), terpisah dari rumble game |
| Lingkaran + glyph teks, asimetris karena gear pojok kanan-atas | Bentuk/icon per tombol (dpad menyatu, shoulder memanjang), state tekan jelas; gear pindah ke area yang tidak menggeser R1/R2 (mis. tengah-atas kecil / tepi) |
| Overlay selalu tampil, menelan semua sentuhan fullscreen | **Auto-hide saat gamepad terhubung** (dengan override manual), opsi sembunyi saat cutscene/menu bila sinyalnya tersedia; sentuhan di luar kontrol diteruskan |
| Edit mode game tetap hidup | Pause selama editor (§4) |
| Profil per orientasi tidak ada | Layout persen sudah orientasi-aman; profil landscape utama, portrait tidak didukung untuk game (keputusan §8) |

Layout default yang diusulkan (landscape): D-Pad kiri-atas + stick kiri
kiri-bawah (keduanya tampil), diamond kanan, stick kanan kanan-bawah,
L2/L1 kiri-atas tepi, R2/R1 kanan-atas tepi simetris, SELECT/START
tengah-bawah kecil, L3/R3 dekat stick masing-masing. Semua bisa digeser/
disembunyikan per tombol.

---

## 6. Gamepad (Bluetooth + USB; soal "WiFi")

### Temuan audit: jalurnya sudah tersambung, belum terverifikasi, tanpa UI

User tidak perlu "menambah support gamepad" dari nol:

- `pad::init()` → `SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER)`;
  `scan_controllers()` membuka sampai 2 `SDL_GameController`, mapping
  posisional A=✕ B=○ X=□ Y=△, Back=Select, shoulder L1/R1, trigger analog
  >12000 → L2/R2 digital, deadzone stick 0,21 + stretch 1,3. Log
  `[PAD] port %d: %s` saat connect.
- Java SDL ikut ter-compile (`SDLControllerManager`, `HIDDeviceManager`,
  `HIDDeviceUSB`): dua jalur sekaligus — **InputDevice Android** (Bluetooth
  pairing sistem + USB-OTG) dan **HIDAPI** (USB langsung, bisa memunculkan
  dialog izin USB; Bluetooth HIDAPI hanya Steam Controller BLE).
- Merge input di `pad::poll()` port 0: keyboard → gamepad SDL → touch
  (tombol OR; stick touch menang per-sumbu — lx touch + ly gamepad bisa
  tercampur, perlu aturan prioritas yang bersih di rancangan).
- Rumble: tanpa gamepad → vibrator HP; dengan gamepad →
  `SDL_GameControllerRumble` dan HP diam. Setting `vibration` hanya
  menggerbangi jalur HP — **rumble gamepad sekarang tidak bisa dimatikan**.

Yang belum ada/berisiko: belum pernah diuji perangkat fisik di HP user;
**pad generik tanpa mapping SDL dibuang diam-diam**
(`!SDL_IsGameController` dilewati, tidak ada fallback joystick mentah,
tidak ada `SDL_GameControllerAddMapping`) — pad Bluetooth murah yang
dikenali Android tapi tidak ada di database SDL akan terdeteksi lalu
diabaikan total; tanpa indikator connect/disconnect selain baris log; tanpa
remapping/deadzone setting/profil; overlay tidak auto-hide; dialog tidak
dirancang navigasi gamepad.

### Rancangan

1. **Verifikasi dulu, baru bangun UI:** uji gamepad Bluetooth + USB-OTG di HP
   user, cari `[PAD]` di log. Ini langkah pertama fase gamepad — jangan
   mengklaim jalan sebelum bukti itu.
2. **Tetap SDL GameController** sebagai jalur input (mapping database +
   HIDAPI + rumble gratis). Jangan tulis jalur `InputDevice` langsung di
   Java untuk input game — menduplikasi SDL dan memutus port 1/rumble.
   `InputManager.InputDeviceListener` di Java hanya untuk UI status.
3. **Fallback pad generik:** joystick mentah dengan mapping default
   posisional + `SDL_GameControllerAddMapping` yang bisa disimpan per
   perangkat (nama/GUID), supaya pad murah tetap bisa dipakai.
4. **UI:** status pad terhubung (nama) di launcher + Pengaturan › Kontrol,
   toast connect/disconnect in-game, overlay touch auto-hide (override
   manual), navigasi dialog dengan gamepad (focus jelas, A=konfirmasi,
   B=kembali) dan pastikan tombol A tidak men-trigger gear.
5. **Remapping:** layar remap per tombol (tekan tombol fisik untuk assign),
   profil per perangkat, deadzone/sensitivitas/invert stick, trigger sebagai
   L2/R2 digital (game tidak memakai tekanan analog).
6. **Rumble:** toggle terpisah HP vs gamepad, intensitas bila API mendukung.
7. **Prioritas input bersih:** gamepad terhubung → stick gamepad menang utuh
   (bukan per-sumbu campur touch); touch tetap bisa menyela tombol bila
   overlay ditampilkan manual.

### Soal "WiFi" — penjelasan jujur

Tidak ada protokol gamepad WiFi standar yang dikenali Android sebagai
`InputDevice`. Yang dijual sebagai "wireless" hampir selalu salah satu dari:
**Bluetooth** (pairing di setting Android, tanpa izin app), **dongle
2,4 GHz** (receiver USB HID — di HP muncul sebagai gamepad USB lewat OTG,
jalur yang sama dengan kabel), atau **USB-OTG kabel**. Ketiganya tercakup
rancangan di atas. "WiFi" murni hanya ada sebagai app HP-lain-jadi-controller
lewat jaringan lokal — itu berarti server UDP + protokol + pairing +
keamanan sendiri di dalam app: fitur terpisah dengan biaya dan risiko
sendiri, **di luar scope rancangan ini** kecuali user memang mau companion
app. Manifest sekarang (`VIBRATE` + `uses-feature gamepad required=false`)
sudah cukup untuk Bluetooth/USB; `BLUETOOTH_CONNECT` hanya perlu bila Steam
Controller BLE mau didukung (keputusan §8).

---

## 7. Rencana tahapan implementasi

Urutan disusun supaya tiap fase bisa diverifikasi di HP user dan tidak ada
fase yang bergantung pada tebakan fase berikutnya. Kesulitan relatif:
S = kecil, M = sedang, L = besar.

| Fase | Isi | Sulit | Verifikasi di HP |
|---|---|---|---|
| **1. Instrumentasi** | Counter §2.4 (histogram frame, timer GPU per fase, culling/state switch, timer realloc FBO, log `[drs]`), kill-switch A/B dari settings, perbaiki semantik gate DRS (fxCmds) | M | Log gerbang bugyosyo + api besar; angka fase terpisah terbaca |
| **2. DRS cepat** | §3 utuh: sinyal ganda, turun 0,25–0,5 dtk, naik prediktif, tangga halus 1,0/1,10/1,15/1,25/1,5/1,75/2,0 (keputusan user), apply di batas frame, indikator | M | Gerbang bugyosyo fixed ceiling 1,25×: turun terasa <1 dtk, tidak osilasi; combat tidak berkedip |
| **3. Lever bugyosyo** | Berdasarkan data fase 1: tile key/encoding, grouped multi-draw, blend/discard kategori aman, skip blit `s_lastFbo`, aniso | M–L | Window terburuk gerbang naik; gambar tidak berubah (cek visual user) |
| **4. Fondasi UI** | Design system `Ui` + palet, satu file persistensi (termasuk layout), satu sumber versi, launcher state-based XML, logs ke diagnostik | M | Launcher dua state, setting lama terbawa, layout touch tidak hilang |
| **5. Settings rombak** | Sub-halaman §4, live preview, edit layout menutup dialog, pause saat menu (sesuai keputusan) | M | Semua setting apply live; tidak ada yang butuh restart |
| **6. Touch ala AetherSX2** | §5: per-tombol visibility/size/opacity, clamp+snap+undo, rollover, combo, haptic, deadzone setting, preset/profil | L | Main combat hanya touch; layout kustom tersimpan lintas proses |
| **7. Gamepad** | Verifikasi BT/USB dulu, lalu status UI, auto-hide overlay, fallback pad generik + mapping tersimpan, remapping, rumble toggle, navigasi dialog | M (verifikasi bisa S bila langsung jalan) | Pad fisik user: connect toast, main, disconnect, remap, rumble |
| **8. Utang teknis** | Pointer dangling `Cmd.src`, invalidasi `fixedBatches`, leak Sheet, alokasi audio callback + stream restart, data race settings (selesai sebagian di fase 2/4), rotasi log | M | Sesi panjang + transisi map berulang tanpa crash/hitam; audio tidak crackle |

Catatan urutan: fase 1–3 adalah jalur performa (keluhan utama); 4–6 jalur
UX; 7 bisa maju lebih awal untuk langkah verifikasinya saja (uji pad fisik
tidak butuh kode baru). Fase 8 dikerjakan oportunistik, kecuali pointer
dangling yang naik prioritas bila crash sesi panjang muncul.

Setiap fase = satu build terpisah, install menimpa, save/setting/backup
slots dipertahankan, dan tidak ada klaim performa sebelum log HP user —
aturan yang sudah berlaku selama ini.

## 8. Keputusan yang menunggu user

1. ~~Langkah internal 1,1× untuk DRS~~ — **sudah diputuskan user
   2026-12-14:** tangga banyak langkah halus 1,0/1,10/1,15/1,25/1,5/1,75/2,0
   untuk UI dan DRS (§3).
2. **Pause saat menu gear/editor terbuka** (§4): aman dari serangan saat
   mengatur, tapi mengubah rasa (AetherSX2 mem-pause). Ya/tidak?
3. **Indikator DRS** (§3): chip kecil saat resolusi berubah, default
   nyala/mati?
4. **Urutan fase:** performa dulu (1→2→3) baru UX, atau UI/touch dulu karena
   itu yang paling terasa sehari-hari? Dan uji gamepad fisik bisa dilakukan
   kapan (perangkatnya apa: Bluetooth, dongle 2,4G, atau kabel USB)?
5. **Steam Controller BLE** (`BLUETOOTH_CONNECT`): perlu atau lewati?
6. **Companion app WiFi controller:** di luar scope kecuali user memang mau
   — konfirmasi dilewati.
7. **Portrait:** game tetap landscape-only (rekomendasi), launcher/logs
   portrait. Setuju?

## 9. Yang tidak dikerjakan

- **Savestate** — ditunda atas keputusan user; backup slots adalah fitur
  save-nya. (Audit kelayakan sudah ada di BUILD_REPORT 0.10 bila suatu hari
  dibuka lagi.)
- **Debug warp** — sudah dihapus di 0.10, tidak dihidupkan lagi.
- **Logic `src/game`** — tidak diubah; semua pekerjaan di HAL/native/glue/UI.
- **Compose/Material Components, jalur InputDevice Java untuk input game,
  ADPF, reorder draw lintas texture/bias tanpa bukti** — ditolak dengan
  alasan di §4/§6/§2.
