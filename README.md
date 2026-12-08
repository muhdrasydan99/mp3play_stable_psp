# Mp3PlayerStable (PSP 3000 + ARK)

Plugin MP3 untuk PSP, ditulis baru dari kosong dengan fokus kepada **stability**.

## Apa yang berbeza daripada plugin lama
- Tiada hook pada display, audio atau kawalan. Plugin cuma baca butang dan main audio sendiri.
- Semua memori statik (sekitar 250 KB dalam ruang plugin). Tiada `malloc` dan tiada memori diambil daripada game.
- Decoder MP3 software (minimp3), jadi tak bergantung pada `avcodec`/`audiocodec`/EDRAM yang selalu bertembung dengan game.
- Sokong sehingga **4096 lagu** (jauh lebih daripada 1000). Subfolder diimbas dan senarai disusun A-Z.
- Channel audio dilepaskan bila pause atau sleep. Kalau game sedang guna channel tu, plugin tunggu dan cuba semula, bukan crash.
- Lagu rosak atau format pelik dilangkau, tidak mematikan plugin.
- Overlay hanya dilukis jika framebuffer sah (dalam VRAM). Boleh dimatikan sepenuhnya (`OVERLAY_SECONDS=0`).

## Kawalan lalai
Tahan butang **NOTE** (butang bunyi di sebelah skrin) dan tekan:

| Kombinasi | Fungsi |
|---|---|
| NOTE + CIRCLE | Play / Pause |
| NOTE + R_TRI | Lagu seterusnya |
| NOTE + L_TRI | Lagu sebelumnya |
| NOTE + UP / DOWN | Volume naik / turun |
| NOTE + SQUARE | Tukar mod: NORMAL, LOOP, RANDOM |
| NOTE + TRIANGLE | Papar info lagu |
| NOTE + SELECT | Kunci / buka kunci kawalan |

Semua boleh diubah dalam `mp3play.ini`.

## Cara build (tanpa pasang apa-apa di PC)
1. Buat akaun di github.com dan klik **New repository** (private pun boleh).
2. Upload **semua** isi folder ini ke repository tersebut. Pastikan folder `.github` ikut sekali.
3. Buka tab **Actions**. Build akan jalan sendiri (sekitar 1 minit).
4. Bila siap, klik run tersebut dan download **Artifacts > mp3play_stable**.
5. Kalau build gagal, buka `build.log` atau salin mesej error dan hantar kepada saya.

## Cara pasang
1. Salin `mp3play_stable.prx` dan `mp3play.ini` ke `ms0:/seplugins/`.
2. Letak lagu dalam `ms0:/MUSIC` (subfolder dibenarkan).
3. Edit `ms0:/seplugins/game.txt` (dan `vsh.txt` jika mahu):
   ```
   ms0:/seplugins/mp3play_stable.prx 1
   ```
4. Mulakan semula PSP / jalankan game.

**Cadangan test:** pasang dalam `game.txt` sahaja dahulu, dan buang baris plugin lama dari `game.txt` dan `vsh.txt`. Jangan jalankan dua plugin muzik serentak.

## Kalau ada masalah
- Set `LOG=1` dalam `mp3play.ini`, ulang masalah tersebut, dan hantar `ms0:/seplugins/mp3play_log.txt`.
- Bagi tahu game apa, dan masa bila ia crash (loading, tekan butang, tukar lagu, sleep).
- Kalau game rasa perlahan, cuba `PRIORITY=0x30` atau bitrate lagu lebih rendah (128 kbps).

## Had yang diketahui
- Hanya MP3. Tag ID3v2 dilangkau, nama lagu dipaparkan daripada nama fail.
- Kombinasi butang masih juga dibaca oleh game (plugin tak tapis input). Pilih kombinasi dengan NOTE untuk elak masalah.
- Overlay dilukis atas framebuffer yang sedang dipaparkan, jadi pada sesetengah game ia mungkin berkelip sedikit.
- Kod ini **belum diuji pada PSP sebenar**. Versi pertama mungkin perlu 1-2 pusingan pembetulan.

Lesen minimp3: CC0 (public domain), dimuat turun semasa build.
