# JSU Piano

Windows için iki oktavlık sanal piyano. Sesler 48 kHz hızında gerçek zamanlı üretilir. **Grand**, **Felt** ve **E-Piano** arasında geçiş yapabilirsin.

## Çalmak için

> **Güvenlik uyarısı** — Microsoft Defender hem mevcut EXE hem de yerel derleme için SpyLoader uyarısı verdi. İnceleme tamamlanana kadar çalıştırılabilir dosya yayımlanmıyor. Koruma uyarılarını göz ardı etmeyin.

Ekrandaki tuşlara fareyle tıkla veya bilgisayar klavyesini kullan.

| Tuş | İşlev |
| --- | --- |
| Boşluk | Notaları uzatır |
| Shift / Ctrl | Sert / yumuşak vuruş |
| Esc | Tüm sesleri keser |

Metronom 80, 100, 120 ve 140 BPM destekler. Ses, yankı ve parlaklık ayrı ayarlanabilir. DOSYA menüsünden kendi nota metnini açıp ÇAL ile dinleyebilirsin.

## Kaynaktan derleme

MinGW-w64 kurulu bir Windows terminalinde proje klasöründen çalıştır.

~~~sh
g++ -std=c++17 -O2 -municode -mwindows -static -o JSU-Piano.exe piyano.cpp -lwinmm -lgdi32 -luser32 -lcomdlg32
~~~

