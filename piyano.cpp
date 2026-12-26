// =====================================================================
//  JSU-Piano — tek dosya, sifir harici bagimlilikli Win32 piyano
//  - 2 oktav gorunen klavye (fare + bilgisayar klavyesi), oktav kaydirma C2..C6
//  - Yumusak modal piyano sesi (inharmonik kisimlar, iki detune tel), 48 kHz
//  - Ses modlari: GRAND / FELT / E-PIANO; Shift sert, Ctrl yumusak velocity
//  - Sustain pedal (Space), SES / REVERB / PARLAKLIK surguleri, stereo VU
//  - Mini metronom (80/100/120/140 BPM) + .txt sequencer (DOSYA / CAL)
//  - ESC = panic; zero-alloc hafif reverb ve metronom tiki; 4x768 waveOut
//  - Sade koyu temali arayuz
//
//  Derleme (MinGW):
//    g++ -std=c++17 -O2 -municode -mwindows -static -o JSU-Piano.exe piyano.cpp -lwinmm -lgdi32 -luser32 -lcomdlg32
// =====================================================================
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600  // SetProcessDPIAware icin (Vista+)
#endif
#include <windows.h>
#include <mmsystem.h>
#include <commdlg.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>


// =====================================================================
//  SES MOTORU
// =====================================================================
namespace jsu {

constexpr int    SR          = 48000;
constexpr int    MAX_SES     = 32;
constexpr int    MAX_KISIM   = 16;
constexpr double PI          = 3.14159265358979323846;

inline double Kis(double x, double alt, double ust) {
  return x < alt ? alt : (x > ust ? ust : x);
}

inline double NotFrekansi(int midi) {
  return 440.0 * std::pow(2.0, (static_cast<double>(midi) - 69.0) / 12.0);
}

inline void NotaAdiYaz(int midi, wchar_t* hedef, int boy) {
  static const wchar_t* const ADLAR[12] = {L"C", L"C#", L"D", L"D#", L"E", L"F",
                                           L"F#", L"G", L"G#", L"A", L"A#", L"B"};
  if (boy <= 0) return;
  if (midi < 0) { hedef[0] = L'-'; if (boy > 1) hedef[1] = 0; return; }
  int oktav = midi / 12 - 1;
  const wchar_t* ad = ADLAR[midi % 12];
  int p = 0;
  while (*ad && p + 1 < boy) hedef[p++] = *ad++;
  if (p + 1 < boy) hedef[p++] = static_cast<wchar_t>(L'0' + oktav % 10);
  hedef[p] = 0;
}

class Motor {
 public:
  // UI thread'inden cagrilir (tek uretici)
  void notaBas(int midi, int hiz) {
    if (midi < 21 || midi > 108) return;
    hiz = hiz < 1 ? 1 : (hiz > 127 ? 127 : hiz);
    it({0, static_cast<uint8_t>(midi), static_cast<uint8_t>(hiz)});
  }
  void notaBirak(int midi) {
    if (midi < 21 || midi > 108) return;
    it({1, static_cast<uint8_t>(midi), 0});
  }
  void panik() {
    sustainGosterge_.store(false, std::memory_order_relaxed);
    it({2, 0, 0});
  }
  void sustainAyarla(bool acik) {
    sustainGosterge_.store(acik, std::memory_order_relaxed);
    it({3, 0, static_cast<uint8_t>(acik ? 1 : 0)});
  }
  bool sustain() const { return sustainGosterge_.load(std::memory_order_relaxed); }

  void sesAyarla(float v) {
    ses_.store(v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v), std::memory_order_relaxed);
  }
  float ses() const { return ses_.load(std::memory_order_relaxed); }
  void reverbAyarla(float v) {
    reverb_.store(v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v), std::memory_order_relaxed);
  }
  float reverb() const { return reverb_.load(std::memory_order_relaxed); }
  void parlaklikAyarla(float v) {
    parlaklik_.store(v < 0.5f ? 0.5f : (v > 1.5f ? 1.5f : v), std::memory_order_relaxed);
  }
  float parlaklik() const { return parlaklik_.load(std::memory_order_relaxed); }
  int aktifSes() const { return aktifSes_.load(std::memory_order_relaxed); }

  // Ses modlari: 0 = GRAND, 1 = FELT, 2 = E-PIANO
  void sesModuAyarla(int m) {
    if (m < 0 || m > 2) return;
    mod_.store(m, std::memory_order_relaxed);
  }
  int sesModu() const { return mod_.load(std::memory_order_relaxed); }

  // Metronom tiki: ses thread'inde sifir tahsisle yumusak sinus tik uretir
  void metronomTik(bool vurgu) { it({4, 0, static_cast<uint8_t>(vurgu ? 1 : 0)}); }

  void process(float* cikti, int kare);

 private:
  // 0 nota bas, 1 nota birak, 2 panik, 3 sustain, 4 metronom tik
  struct Olay { uint8_t tur, nota, hiz; };

  void it(const Olay& o) {
    uint32_t y = yaz_.load(std::memory_order_relaxed);
    uint32_t r = oku_.load(std::memory_order_acquire);
    if (y - r >= KUYRUK_KAP) return;
    kuyruk_[y & (KUYRUK_KAP - 1)] = o;
    yaz_.store(y + 1, std::memory_order_release);
  }
  bool cek(Olay& o) {
    uint32_t r = oku_.load(std::memory_order_relaxed);
    if (r == yaz_.load(std::memory_order_acquire)) return false;
    o = kuyruk_[r & (KUYRUK_KAP - 1)];
    oku_.store(r + 1, std::memory_order_release);
    return true;
  }

  struct Kisim {
    double reA, imA, rReA, rImA;
    double reB, imB, rReB, rImB;
  };

  // Sifir tahsisli, sabit tamponlu (Freeverb tipi) hafif stereo reverb.
  // 48 kHz icin olculmus gecikme uzunluklari; 8 paralel comb + 4 allpass.
  struct Oda {
    static constexpr int KS = 8;
    static constexpr int AS = 4;
    static constexpr int KOMB_UZ[KS] = {1215, 1293, 1390, 1476, 1548, 1623, 1695, 1760};
    static constexpr int AP_UZ[AS] = {605, 480, 371, 245};
    static constexpr int YAYILIM = 25;
    static constexpr double GERI = 0.86;
    static constexpr double SONUM = 0.30;
    static constexpr double GIRIS = 0.012;

    float kombTampon[2][KS][1800]{};
    int kombIndeks[2][KS]{};
    float kombFiltre[2][KS]{};
    float apTampon[2][AS][640]{};
    int apIndeks[2][AS]{};

    inline void isle(double girisL, double girisR, double& islakL, double& islakR) {
      const double giris = (girisL + girisR) * 0.5 * GIRIS;
      double sonuc[2];
      for (int kanal = 0; kanal < 2; ++kanal) {
        double toplam = 0.0;
        for (int c = 0; c < KS; ++c) {
          const int uzunluk = KOMB_UZ[c] + (kanal ? YAYILIM : 0);
          int idx = kombIndeks[kanal][c];
          const double cikis = kombTampon[kanal][c][idx];
          const double filtre = cikis * (1.0 - SONUM) + kombFiltre[kanal][c] * SONUM;
          kombFiltre[kanal][c] = static_cast<float>(filtre);
          kombTampon[kanal][c][idx] = static_cast<float>(giris + filtre * GERI);
          if (++idx >= uzunluk) idx = 0;
          kombIndeks[kanal][c] = idx;
          toplam += cikis;
        }
        for (int a = 0; a < AS; ++a) {
          const int uzunluk = AP_UZ[a] + (kanal ? YAYILIM : 0);
          int idx = apIndeks[kanal][a];
          const double bufCikis = apTampon[kanal][a][idx];
          apTampon[kanal][a][idx] = static_cast<float>(toplam + bufCikis * 0.5);
          if (++idx >= uzunluk) idx = 0;
          apIndeks[kanal][a] = idx;
          toplam = bufCikis - toplam;
        }
        sonuc[kanal] = toplam;
      }
      islakL = sonuc[0];
      islakR = sonuc[1];
    }

    void temizle() {
      std::memset(kombTampon, 0, sizeof(kombTampon));
      std::memset(kombIndeks, 0, sizeof(kombIndeks));
      std::memset(kombFiltre, 0, sizeof(kombFiltre));
      std::memset(apTampon, 0, sizeof(apTampon));
      std::memset(apIndeks, 0, sizeof(apIndeks));
    }
  };

  struct Ses {
    bool etkin = false;
    bool basili = false;
    bool serbest = false;
    bool attackTamam = false;
    int nota = 0;
    double zarf = 0.0;
    double attackArtis = 0.0;
    double relCarpan = 0.0;
    double panLA, panRA, panLB, panRB;
    double tremDerinlik = 0.0;
    double tremFaz = 0.0;
    double tremArtis = 0.0;
    int kismiSayisi = 0;
    Kisim kismi[MAX_KISIM];
    uint64_t yas = 0;
  };

  struct MetroTik {
    double faz = 0.0, zarf = 0.0, artis = 0.0, sonum = 0.0;
    double attackArtis = 0.0, tepe = 0.0;
    bool attackTamam = false;
  };

  static uint32_t Karistir(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
  }

  Ses& SesSec() {
    for (int i = 0; i < MAX_SES; ++i)
      if (!sesler_[i].etkin) return sesler_[i];
    int enIyi = 0;
    double enIyiZarf = 2.0;
    for (int i = 0; i < MAX_SES; ++i) {
      const Ses& s = sesler_[i];
      if (!s.basili && s.zarf < enIyiZarf) { enIyiZarf = s.zarf; enIyi = i; }
    }
    if (enIyiZarf < 2.0) return sesler_[enIyi];
    enIyi = 0; enIyiZarf = 2.0;
    for (int i = 0; i < MAX_SES; ++i)
      if (sesler_[i].zarf < enIyiZarf) { enIyiZarf = sesler_[i].zarf; enIyi = i; }
    return sesler_[enIyi];
  }

  void Baslat(Ses& s, int nota, int hiz) {
    s = Ses{};
    const double v = static_cast<double>(hiz) / 127.0;
    const double f0 = NotFrekansi(nota);

    s.etkin = true;
    s.basili = true;
    s.nota = nota;
    s.yas = ++sayac_;

    uint32_t rng = Karistir(0x9E3779B9u * static_cast<uint32_t>(nota + 1) +
                            static_cast<uint32_t>(hiz) * 2654435761u);
    auto rnd = [&]() {
      rng = rng * 1664525u + 1013904223u;
      return static_cast<double>((rng >> 8) & 0xFFFFFFu) / 16777216.0;
    };
    const double r1 = rnd();
    const double r2 = rnd();

    // Ses modu: GRAND (mevcut), FELT (yumusak/boguk), E-PIANO (saf harmonik + tremolo)
    const int mod = mod_.load(std::memory_order_relaxed);
    double modCut = 1.0, modTilt = 1.0, modInharm = 1.0, modAtak = 1.0, modGain = 1.0;
    if (mod == 1) {            // FELT: kisilmis tiz, daha uzun atak, hafif kisik seviye
      modCut = 0.52; modTilt = 1.35; modAtak = 1.7; modGain = 0.92;
    } else if (mod == 2) {     // E-PIANO: inharmonisite neredeyse sifir + tremolo
      modInharm = 0.08; modCut = 0.90; modTilt = 1.15; modGain = 0.98;
    }

    // Inharmonisite: f_k = k * f0 * sqrt(1 + B k^2)
    double B = 0.00018 * modInharm *
               std::pow(2.0, (static_cast<double>(nota) - 48.0) / 12.0 * 0.75);
    B = Kis(B, 0.00001, 0.01);

    const double parlak = parlaklik_.load(std::memory_order_relaxed);
    const double vurma = Kis(0.12 + 0.02 * r1, 0.08, 0.16);
    const double cutoff = 3800.0 * parlak * modCut * (0.55 + 0.65 * v);
    double tilt = Kis(((2.35 - 1.0 * v) * modTilt) / (0.72 + 0.28 * parlak), 0.7, 3.6);
    double t60Tabani = 12.0 * std::pow(0.5, (static_cast<double>(nota) - 21.0) / 26.0);
    t60Tabani = Kis(t60Tabani, 0.5, 20.0);

    const double detuneCent = (0.35 + 0.35 * r2);
    const double detRatio = std::pow(2.0, detuneCent / 1200.0);

    double toplamAmp = 0.0;
    int n = 0;
    for (int k = 1; k <= MAX_KISIM; ++k) {
      double fk = k * f0 * std::sqrt(1.0 + B * k * k);
      if (fk > 0.44 * SR) break;

      double comb = std::fabs(std::sin(PI * k * vurma));
      if (comb < 0.04) comb = 0.04;
      double amp = comb * std::pow(static_cast<double>(k), -tilt);
      amp *= std::exp(-std::pow(fk / cutoff, 1.5));

      double t60 = t60Tabani /
                   (1.0 + 0.28 * std::pow(static_cast<double>(k - 1), 0.95));
      t60 /= (1.0 + fk / 9000.0);
      t60 = Kis(t60, 0.05, 30.0);
      const double sonum = std::exp(-6.907755278982137 / (t60 * SR));

      const double wA = 2.0 * PI * fk * detRatio / SR;
      const double wB = 2.0 * PI * fk / detRatio / SR;

      Kisim& p = s.kismi[n];
      p.reA = amp; p.imA = 0.0;
      p.rReA = sonum * std::cos(wA);
      p.rImA = sonum * std::sin(wA);
      p.reB = amp; p.imB = 0.0;
      p.rReB = sonum * std::cos(wB);
      p.rImB = sonum * std::sin(wB);
      toplamAmp += 2.0 * amp;
      ++n;
    }
    s.kismiSayisi = n;

    const double hizGain = 0.08 + 0.92 * std::pow(v, 1.65);
    const double normal = toplamAmp > 1e-12 ? 1.0 / toplamAmp : 0.0;
    const double notaGain = 0.82 * modGain * hizGain * normal;
    for (int i = 0; i < n; ++i) {
      s.kismi[i].reA *= notaGain;
      s.kismi[i].reB *= notaGain;
    }

    // Stereo yerlesim: bas hafif solda, tiz hafif sagda
    const double pan = Kis((nota - 72.0) / 40.0, -0.35, 0.35);
    const double yayilim = 0.08;
    const double aciA = (Kis(pan - yayilim, -1.0, 1.0) + 1.0) * PI * 0.25;
    const double aciB = (Kis(pan + yayilim, -1.0, 1.0) + 1.0) * PI * 0.25;
    s.panLA = std::cos(aciA); s.panRA = std::sin(aciA);
    s.panLB = std::cos(aciB); s.panRB = std::sin(aciB);

    // Yumusak atak (~2.5 ms; FELT'te daha yavas)
    s.attackArtis = 1.0 / (0.0025 * modAtak * SR);
    s.zarf = 0.0;
    s.attackTamam = false;

    // E-PIANO: hafif tremolo (~4.6 Hz, %10 genlik)
    if (mod == 2) {
      s.tremDerinlik = 0.10;
      s.tremFaz = r2 * 2.0 * PI;
      s.tremArtis = 2.0 * PI * 4.6 / SR;
    }

    // Tus birakma: damper sonumu (tizde daha hizli)
    double relT60 = 0.32 * std::pow(2.0, -(static_cast<double>(nota) - 21.0) / 42.0);
    relT60 = Kis(relT60, 0.06, 0.5);
    s.relCarpan = std::exp(-6.907755278982137 / (relT60 * SR));
    s.serbest = false;
  }

  void OlayIsle(const Olay& o) {
    if (o.tur == 0) {
      if (o.nota < 21 || o.nota > 108) return;
      if (basiliRef_[o.nota] < 255) ++basiliRef_[o.nota];
      Ses& s = SesSec();
      Baslat(s, o.nota, o.hiz);
    } else if (o.tur == 1) {
      if (o.nota < 21 || o.nota > 108) return;
      if (basiliRef_[o.nota] > 0) --basiliRef_[o.nota];
      if (basiliRef_[o.nota] > 0) return;  // ayni notayi baska bir kaynak tutuyor
      for (int i = 0; i < MAX_SES; ++i) {
        Ses& s = sesler_[i];
        if (s.etkin && s.nota == o.nota && s.basili) {
          s.basili = false;
          if (!sustain_) s.serbest = true;
        }
      }
    } else if (o.tur == 2) {
      const double hizli = std::exp(-6.907755278982137 / (0.02 * SR));
      for (int i = 0; i < MAX_SES; ++i) {
        Ses& s = sesler_[i];
        if (!s.etkin) continue;
        s.basili = false;
        s.serbest = true;
        s.relCarpan = hizli;
      }
      sustain_ = false;
      revKes_ = true;  // panikte reverb kuyrugunu da birlikte sustur
      std::memset(basiliRef_, 0, sizeof(basiliRef_));
      metro_.tepe = 0.0;
      metro_.zarf = 0.0;
    } else if (o.tur == 3) {
      const bool yeni = o.hiz != 0;
      if (yeni == sustain_) return;
      sustain_ = yeni;
      for (int i = 0; i < MAX_SES; ++i) {
        Ses& s = sesler_[i];
        if (!s.etkin) continue;
        if (!sustain_) {
          if (!s.basili) s.serbest = true;
        } else {
          // Pedal yeniden basildi: hala duyulur haldeki sesleri kurtar
          if (s.serbest && !s.basili && s.zarf > 0.01) s.serbest = false;
        }
      }
    } else if (o.tur == 4) {
      const bool vurgu = o.hiz != 0;
      metro_.faz = 0.0;
      metro_.zarf = 0.0;
      metro_.artis = 2.0 * PI * (vurgu ? 1760.0 : 1320.0) / SR;
      metro_.sonum = std::exp(-6.907755278982137 / ((vurgu ? 0.055 : 0.045) * SR));
      metro_.attackArtis = 1.0 / (0.0015 * SR);
      metro_.attackTamam = false;
      metro_.tepe = vurgu ? 0.20 : 0.13;
    }
  }

  static constexpr uint32_t KUYRUK_KAP = 64;
  Olay kuyruk_[KUYRUK_KAP]{};
  std::atomic<uint32_t> yaz_{0};
  std::atomic<uint32_t> oku_{0};
  std::atomic<int> aktifSes_{0};
  std::atomic<float> ses_{0.85f};
  std::atomic<float> reverb_{0.25f};
  std::atomic<float> parlaklik_{1.0f};
  std::atomic<bool> sustainGosterge_{false};
  std::atomic<int> mod_{0};
  Ses sesler_[MAX_SES];
  Oda oda_;
  MetroTik metro_;
  uint8_t basiliRef_[128]{};
  bool sustain_ = false;
  bool revKes_ = false;
  double revZarf_ = 1.0;
  uint64_t sayac_ = 0;
};

void Motor::process(float* cikti, int kare) {
  Olay o;
  while (cek(o)) OlayIsle(o);
  sustainGosterge_.store(sustain_, std::memory_order_relaxed);

  const double ana = ses_.load(std::memory_order_relaxed);
  const double revMix = reverb_.load(std::memory_order_relaxed);
  for (int i = 0; i < kare; ++i) {
    double sol = 0.0, sag = 0.0;
    for (int vi = 0; vi < MAX_SES; ++vi) {
      Ses& s = sesler_[vi];
      if (!s.etkin) continue;

      if (!s.attackTamam) {
        s.zarf += s.attackArtis;
        if (s.zarf >= 1.0) { s.zarf = 1.0; s.attackTamam = true; }
      } else if (s.serbest) {
        s.zarf *= s.relCarpan;
        if (s.zarf < 0.0004) { s.etkin = false; continue; }
      }

      double aToplam = 0.0, bToplam = 0.0;
      const int n = s.kismiSayisi;
      Kisim* pk = s.kismi;
      for (int k = 0; k < n; ++k) {
        double re = pk[k].reA * pk[k].rReA - pk[k].imA * pk[k].rImA;
        double im = pk[k].reA * pk[k].rImA + pk[k].imA * pk[k].rReA;
        pk[k].reA = re; pk[k].imA = im;
        aToplam += im;

        re = pk[k].reB * pk[k].rReB - pk[k].imB * pk[k].rImB;
        im = pk[k].reB * pk[k].rImB + pk[k].imB * pk[k].rReB;
        pk[k].reB = re; pk[k].imB = im;
        bToplam += im;
      }

      double sesL = (aToplam * s.panLA + bToplam * s.panLB) * s.zarf;
      double sesR = (aToplam * s.panRA + bToplam * s.panRB) * s.zarf;
      if (s.tremDerinlik > 0.0) {
        const double trem = 1.0 + s.tremDerinlik * std::sin(s.tremFaz);
        sesL *= trem;
        sesR *= trem;
        s.tremFaz += s.tremArtis;
        if (s.tremFaz >= 2.0 * PI) s.tremFaz -= 2.0 * PI;
      }
      sol += sesL;
      sag += sesR;
    }

    // Metronom tiki (ses thread'i icinde sifir tahsis)
    if (metro_.tepe > 0.0) {
      if (!metro_.attackTamam) {
        metro_.zarf += metro_.attackArtis;
        if (metro_.zarf >= 1.0) { metro_.zarf = 1.0; metro_.attackTamam = true; }
      } else {
        metro_.zarf *= metro_.sonum;
        if (metro_.zarf < 0.0002) { metro_.zarf = 0.0; metro_.tepe = 0.0; }
      }
      metro_.faz += metro_.artis;
      if (metro_.faz >= 2.0 * PI) metro_.faz -= 2.0 * PI;
      const double tik = std::sin(metro_.faz) * metro_.zarf * metro_.tepe;
      sol += tik;
      sag += tik;
    }

    double islakL = 0.0, islakR = 0.0;
    oda_.isle(sol, sag, islakL, islakR);
    if (revKes_) {
      revZarf_ *= 0.9928;  // ~20 ms sonum
      islakL *= revZarf_;
      islakR *= revZarf_;
      if (revZarf_ < 0.001) {
        oda_.temizle();
        revZarf_ = 1.0;
        revKes_ = false;
      }
    }
    double yL = (sol + islakL * revMix) * ana;
    double yR = (sag + islakR * revMix) * ana;
    constexpr double ESIK = 0.86;
    if (yL > ESIK) yL = ESIK + (1.0 - ESIK) * (1.0 - std::exp(-(yL - ESIK) / (1.0 - ESIK)));
    else if (yL < -ESIK) yL = -ESIK - (1.0 - ESIK) * (1.0 - std::exp(-(-yL - ESIK) / (1.0 - ESIK)));
    if (yR > ESIK) yR = ESIK + (1.0 - ESIK) * (1.0 - std::exp(-(yR - ESIK) / (1.0 - ESIK)));
    else if (yR < -ESIK) yR = -ESIK - (1.0 - ESIK) * (1.0 - std::exp(-(-yR - ESIK) / (1.0 - ESIK)));

    cikti[2 * i] = static_cast<float>(yL);
    cikti[2 * i + 1] = static_cast<float>(yR);
  }

  int aktif = 0;
  for (int i = 0; i < MAX_SES; ++i) if (sesler_[i].etkin) ++aktif;
  aktifSes_.store(aktif, std::memory_order_relaxed);
}

}  // namespace jsu

// =====================================================================
//  SES CIKISI (waveOut) ve MOTOR
// =====================================================================
static jsu::Motor g_motor;

constexpr int SES_ORNEK = 768;
constexpr int SES_TAMPON = 4;

struct SesArabellegi {
  WAVEHDR hdr{};
  int16_t veri[SES_ORNEK * 2]{};
  float gecici[SES_ORNEK * 2]{};
};

static std::atomic<float> g_tepeL{0.0f};
static std::atomic<float> g_tepeR{0.0f};
static HWAVEOUT g_wave = nullptr;
static HANDLE g_sesOlayi = nullptr;
static HANDLE g_sesThread = nullptr;
static std::atomic<bool> g_sesCalisiyor{false};
static bool g_sesHazir = false;
static SesArabellegi g_tampon[SES_TAMPON];

static void TamponDoldur(int i) {
  SesArabellegi& t = g_tampon[i];
  g_motor.process(t.gecici, SES_ORNEK);
  float tepeL = 0.0f, tepeR = 0.0f;
  for (int n = 0; n < SES_ORNEK; ++n) {
    float l = t.gecici[2 * n], r = t.gecici[2 * n + 1];
    if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
    if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
    const float al = l < 0.0f ? -l : l;
    const float ar = r < 0.0f ? -r : r;
    if (al > tepeL) tepeL = al;
    if (ar > tepeR) tepeR = ar;
    t.veri[2 * n] = static_cast<int16_t>(std::lround(l * 32767.0f));
    t.veri[2 * n + 1] = static_cast<int16_t>(std::lround(r * 32767.0f));
  }
  g_tepeL.store(tepeL, std::memory_order_relaxed);
  g_tepeR.store(tepeR, std::memory_order_relaxed);
  waveOutWrite(g_wave, &t.hdr, sizeof(WAVEHDR));
}

static DWORD WINAPI SesThreadProc(LPVOID) {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
  for (int i = 0; i < SES_TAMPON; ++i) TamponDoldur(i);
  while (g_sesCalisiyor.load(std::memory_order_acquire)) {
    WaitForSingleObject(g_sesOlayi, 100);
    if (!g_sesCalisiyor.load(std::memory_order_acquire)) break;
    for (int i = 0; i < SES_TAMPON; ++i)
      if (g_tampon[i].hdr.dwFlags & WHDR_DONE) TamponDoldur(i);
  }
  return 0;
}

static bool SesBaslat() {
  WAVEFORMATEX wf{};
  wf.wFormatTag = WAVE_FORMAT_PCM;
  wf.nChannels = 2;
  wf.nSamplesPerSec = jsu::SR;
  wf.wBitsPerSample = 16;
  wf.nBlockAlign = 4;
  wf.nAvgBytesPerSec = jsu::SR * 4;

  g_sesOlayi = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!g_sesOlayi) return false;
  if (waveOutOpen(&g_wave, WAVE_MAPPER, &wf, reinterpret_cast<DWORD_PTR>(g_sesOlayi),
                  0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
    CloseHandle(g_sesOlayi); g_sesOlayi = nullptr; g_wave = nullptr;
    return false;
  }
  for (int i = 0; i < SES_TAMPON; ++i) {
    WAVEHDR& h = g_tampon[i].hdr;
    h.lpData = reinterpret_cast<LPSTR>(g_tampon[i].veri);
    h.dwBufferLength = SES_ORNEK * 2 * sizeof(int16_t);
    waveOutPrepareHeader(g_wave, &h, sizeof(WAVEHDR));
  }
  g_sesCalisiyor.store(true, std::memory_order_release);
  g_sesThread = CreateThread(nullptr, 0, SesThreadProc, nullptr, 0, nullptr);
  if (!g_sesThread) { g_sesCalisiyor.store(false); return false; }
  g_sesHazir = true;
  return true;
}

static void SesDurdur() {
  if (g_sesCalisiyor.exchange(false, std::memory_order_acq_rel)) {
    if (g_sesOlayi) SetEvent(g_sesOlayi);
    if (g_sesThread) { WaitForSingleObject(g_sesThread, 2000); CloseHandle(g_sesThread); g_sesThread = nullptr; }
  }
  if (g_wave) {
    waveOutReset(g_wave);
    for (int i = 0; i < SES_TAMPON; ++i) waveOutUnprepareHeader(g_wave, &g_tampon[i].hdr, sizeof(WAVEHDR));
    waveOutClose(g_wave);
    g_wave = nullptr;
  }
  if (g_sesOlayi) { CloseHandle(g_sesOlayi); g_sesOlayi = nullptr; }
  g_sesHazir = false;
}

// =====================================================================
//  ARAYUZ
// =====================================================================
static const COLORREF C_ARKA    = RGB(16, 18, 23);
static const COLORREF C_UST     = RGB(23, 26, 33);
static const COLORREF C_CIZGI   = RGB(42, 47, 58);
static const COLORREF C_METIN   = RGB(230, 232, 238);
static const COLORREF C_SOLUK   = RGB(122, 131, 148);
static const COLORREF C_VURGU   = RGB(232, 180, 92);
static const COLORREF C_KONTROL = RGB(31, 35, 44);
static const COLORREF C_KONTROL_KENAR = RGB(58, 65, 80);

static const COLORREF C_BEYAZ     = RGB(219, 215, 204);
static const COLORREF C_BEYAZ_UST = RGB(236, 233, 225);
static const COLORREF C_BEYAZ_ALT = RGB(188, 184, 173);
static const COLORREF C_SIYAH     = RGB(27, 30, 38);
static const COLORREF C_SIYAH_UST = RGB(49, 54, 66);
static const COLORREF C_SIYAH_ALT = RGB(10, 12, 16);

static const COLORREF C_AKTIF     = RGB(232, 180, 92);
static const COLORREF C_AKTIF_UST = RGB(246, 206, 134);
static const COLORREF C_AKTIF_ALT = RGB(186, 132, 48);

static HFONT g_fBaslik = nullptr;
static HFONT g_fAlt = nullptr;
static HFONT g_fTus = nullptr;
static HFONT g_fNot = nullptr;
static HFONT g_fEtiket = nullptr;

static HDC g_arkaDc = nullptr;
static HBITMAP g_arkaBmp = nullptr;
static HBITMAP g_eskiBmp = nullptr;

constexpr int UST_YUKSEKLIK = 120;
constexpr int TEMEL_MIN = 36;  // C2
constexpr int TEMEL_MAX = 84;  // C6

struct PiyanoTus {
  int midi;
  bool siyah;
  RECT rc;
  const wchar_t* tusEtiketi;
  wchar_t notaAdi[4];
};

struct DiziAdim {
  uint8_t sayi = 0;
  uint8_t nota[8]{};
};

static PiyanoTus g_tuslar[25];
static RECT g_klavyeRc{};
static int g_temelNota = 60;  // gorunen 2 oktavligin en dusuk notasi (C4)
static int g_basiliSayac[128]{};
static int g_tusNota[256]{};  // VK -> MIDI (0 = basili degil)
static int g_fareNota = -1;
static bool g_kirli = true;

static float g_sesDeger = 0.85f;
static float g_reverbDeger = 0.25f;
static float g_parlaklikDeger = 0.5f;  // 0..1 -> motor parlaklik 0.5..1.5
static float g_vuL = 0.0f, g_vuR = 0.0f;
static int g_surukleSlider = -1;

static RECT g_rcOctAsagi{230, 10, 258, 40};
static RECT g_rcOctYukari{298, 10, 326, 40};
static RECT g_rcOctEtiket{258, 10, 298, 40};
static RECT g_rcSustain{342, 10, 452, 40};
static RECT g_rcSlider[3]{};
static RECT g_rcMod[3]{};
static RECT g_rcMetro{};
static RECT g_rcBpm{};
static RECT g_rcDosya{};
static RECT g_rcCal{};

static bool g_metroAcik = false;
static int g_bpm = 120;
static int g_metroVurus = 0;
static uint64_t g_sonrakiMetro = 0;
static const int BPM_SECENEKLERI[4] = {80, 100, 120, 140};

static std::vector<DiziAdim> g_dizi;
static wchar_t g_diziAd[96] = L"";
static bool g_caliyor = false;
static size_t g_adim = 0;
static uint64_t g_sonrakiAdim = 0;
static uint8_t g_seqCalan[8]{};
static int g_seqCalanSayi = 0;
static HWND g_hwnd = nullptr;

static void IntYazW(int v, wchar_t* hedef) {
  wchar_t gecici[12];
  int n = 0;
  if (v <= 0) {
    gecici[n++] = L'0';
  } else {
    while (v > 0) { gecici[n++] = static_cast<wchar_t>(L'0' + v % 10); v /= 10; }
  }
  int p = 0;
  while (n > 0) hedef[p++] = gecici[--n];
  hedef[p] = 0;
}

static const struct { int vk; int offset; } ESLEME[] = {
    {'Z', 0},  {'S', 1},  {'X', 2},  {'D', 3},  {'C', 4},  {'V', 5},  {'G', 6},
    {'B', 7},  {'H', 8},  {'N', 9},  {'J', 10}, {'M', 11}, {'Q', 12}, {'2', 13},
    {'W', 14}, {'3', 15}, {'E', 16}, {'R', 17}, {'5', 18}, {'T', 19}, {'6', 20},
    {'Y', 21}, {'7', 22}, {'U', 23}, {'I', 24},
};

static const wchar_t* const TUS_ETIKETLERI[25] = {
    L"Z", L"S", L"X", L"D", L"C", L"V", L"G", L"B", L"H", L"N", L"J", L"M",
    L"Q", L"2", L"W", L"3", L"E", L"R", L"5", L"T", L"6", L"Y", L"7", L"U", L"I",
};

static void NotaBas(int midi, int hiz) {
  if (midi < 21 || midi > 108) return;
  if (g_basiliSayac[midi] == 0) g_kirli = true;
  ++g_basiliSayac[midi];
  g_motor.notaBas(midi, hiz);
}

static void NotaBirak(int midi) {
  if (midi < 0 || midi > 127) return;
  if (g_basiliSayac[midi] > 0) {
    --g_basiliSayac[midi];
    if (g_basiliSayac[midi] == 0) g_kirli = true;
  }
  g_motor.notaBirak(midi);
}

static bool TusBasiliMi(int midi) { return g_basiliSayac[midi] > 0; }

static void YerlesimKur(HWND hwnd) {
  RECT rc;
  GetClientRect(hwnd, &rc);
  const int W = rc.right;
  const int H = rc.bottom;

  // Ust bar kontrol yerlesimi
  g_rcOctAsagi  = {230, 10, 258, 40};
  g_rcOctEtiket = {258, 10, 298, 40};
  g_rcOctYukari = {298, 10, 326, 40};
  g_rcSustain   = {342, 10, 452, 40};
  g_rcMod[0]    = {460, 10, 520, 40};
  g_rcMod[1]    = {524, 10, 572, 40};
  g_rcMod[2]    = {576, 10, 648, 40};
  g_rcMetro     = {656, 10, 716, 40};
  g_rcBpm       = {720, 10, 786, 40};
  g_rcDosya     = {794, 10, 852, 40};
  g_rcCal       = {856, 10, 908, 40};
  const int sm = 26, sg = 20;
  const int sw = std::max(40, (W - 2 * sm - 2 * sg) / 3);
  for (int i = 0; i < 3; ++i) {
    const int x0 = sm + i * (sw + sg);
    g_rcSlider[i] = {x0, 72, x0 + sw, 114};
  }

  g_klavyeRc = {26, UST_YUKSEKLIK + 14, W - 26, H - 26};
  const int kw = g_klavyeRc.right - g_klavyeRc.left;
  const int kh = g_klavyeRc.bottom - g_klavyeRc.top;
  if (kw < 60 || kh < 40) return;
  const double ww = static_cast<double>(kw) / 15.0;
  const int bw = static_cast<int>(std::lround(ww * 0.58));
  const int bh = static_cast<int>(std::lround(kh * 0.62));

  int beyazIdx = 0;
  int ti = 0;
  for (int k = 0; k < 25; ++k) {
    const int midi = g_temelNota + k;
    const int pc = midi % 12;
    const bool siyah = (pc == 1 || pc == 3 || pc == 6 || pc == 8 || pc == 10);
    PiyanoTus& t = g_tuslar[ti];
    t.midi = midi;
    t.siyah = siyah;
    t.tusEtiketi = TUS_ETIKETLERI[k];
    t.notaAdi[0] = 0;
    if (!siyah) {
      const int x0 = g_klavyeRc.left + static_cast<int>(std::lround(beyazIdx * ww));
      const int x1 = g_klavyeRc.left + static_cast<int>(std::lround((beyazIdx + 1) * ww));
      t.rc = {x0, g_klavyeRc.top, x1, g_klavyeRc.bottom};
      jsu::NotaAdiYaz(midi, t.notaAdi, 4);
      ++beyazIdx;
    } else {
      const double merkez = g_klavyeRc.left + beyazIdx * ww;
      const int x0 = static_cast<int>(std::lround(merkez - bw * 0.5));
      t.rc = {x0, g_klavyeRc.top, x0 + bw, g_klavyeRc.top + bh};
    }
    ++ti;
  }
}

static bool NoktaIcinde(const RECT& r, int x, int y) {
  return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// Shift = sert/parlak, Ctrl = yumusak, aksi halde normal
static int KlavyeHizi(bool shift, bool ctrl) {
  if (shift) return 125;
  if (ctrl) return 55;
  return 100;
}

static void OktavDegistir(HWND hwnd, int yeni) {
  yeni = yeni < TEMEL_MIN ? TEMEL_MIN : (yeni > TEMEL_MAX ? TEMEL_MAX : yeni);
  if (yeni == g_temelNota) return;
  if (g_fareNota >= 0) {
    NotaBirak(g_fareNota);
    g_fareNota = -1;
    ReleaseCapture();
  }
  g_temelNota = yeni;
  YerlesimKur(hwnd);
  g_kirli = true;
}

static void SliderDegerUygula(int idx, int x) {
  const RECT& r = g_rcSlider[idx];
  const double x0 = r.left + 7.0;
  const double x1 = r.right - 7.0;
  const double t = jsu::Kis((static_cast<double>(x) - x0) / (x1 > x0 ? x1 - x0 : 1.0),
                            0.0, 1.0);
  const float ft = static_cast<float>(t);
  if (idx == 0) {
    g_sesDeger = ft;
    g_motor.sesAyarla(ft);
  } else if (idx == 1) {
    g_reverbDeger = ft;
    g_motor.reverbAyarla(ft);
  } else {
    g_parlaklikDeger = ft;
    g_motor.parlaklikAyarla(0.5f + ft);
  }
  g_kirli = true;
}

static int TusBul(int x, int y) {
  for (int i = 0; i < 25; ++i) {
    const PiyanoTus& t = g_tuslar[i];
    if (t.siyah && x >= t.rc.left && x < t.rc.right && y >= t.rc.top && y < t.rc.bottom)
      return t.midi;
  }
  for (int i = 0; i < 25; ++i) {
    const PiyanoTus& t = g_tuslar[i];
    if (!t.siyah && x >= t.rc.left && x < t.rc.right && y >= t.rc.top && y < t.rc.bottom)
      return t.midi;
  }
  return -1;
}

static void ArkaTamponKur(HWND hwnd) {
  if (g_arkaDc) { DeleteDC(g_arkaDc); g_arkaDc = nullptr; }
  if (g_arkaBmp) { DeleteObject(g_arkaBmp); g_arkaBmp = nullptr; }
  RECT rc;
  GetClientRect(hwnd, &rc);
  HDC ekran = GetDC(hwnd);
  g_arkaDc = CreateCompatibleDC(ekran);
  g_arkaBmp = CreateCompatibleBitmap(ekran, rc.right > 0 ? rc.right : 1, rc.bottom > 0 ? rc.bottom : 1);
  g_eskiBmp = static_cast<HBITMAP>(SelectObject(g_arkaDc, g_arkaBmp));
  ReleaseDC(hwnd, ekran);
}

static void TusCiz(HDC dc, const PiyanoTus& t, bool basili) {
  RECT r = t.rc;
  COLORREF ana, ust, alt, kenar, yazi;
  if (t.siyah) {
    ana = basili ? C_AKTIF_ALT : C_SIYAH;
    ust = basili ? C_AKTIF_UST : C_SIYAH_UST;
    alt = basili ? C_AKTIF : C_SIYAH_ALT;
    kenar = RGB(8, 9, 12);
    yazi = basili ? RGB(40, 30, 12) : RGB(150, 157, 172);
  } else {
    ana = basili ? C_AKTIF : C_BEYAZ;
    ust = basili ? C_AKTIF_UST : C_BEYAZ_UST;
    alt = basili ? C_AKTIF_ALT : C_BEYAZ_ALT;
    kenar = RGB(26, 29, 36);
    yazi = basili ? RGB(48, 36, 14) : RGB(112, 106, 94);
  }

  HBRUSH firca = CreateSolidBrush(ana);
  FillRect(dc, &r, firca);
  DeleteObject(firca);

  // Ust ve alt derinlik seritleri
  RECT ustRc{r.left, r.top, r.right, r.top + 3};
  firca = CreateSolidBrush(ust);
  FillRect(dc, &ustRc, firca);
  DeleteObject(firca);
  RECT altRc{r.left, r.bottom - 3, r.right, r.bottom};
  firca = CreateSolidBrush(alt);
  FillRect(dc, &altRc, firca);
  DeleteObject(firca);

  // 1px cerceve
  HPEN kalem = CreatePen(PS_SOLID, 1, kenar);
  HPEN eskiKalem = static_cast<HPEN>(SelectObject(dc, kalem));
  HBRUSH eskiFirca = static_cast<HBRUSH>(SelectObject(dc, GetStockObject(NULL_BRUSH)));
  Rectangle(dc, r.left, r.top, r.right, r.bottom);
  SelectObject(dc, eskiFirca);
  SelectObject(dc, eskiKalem);
  DeleteObject(kalem);

  // Bilgisayar klavye etiketi (tusun altina yakin)
  RECT yaziRc{r.left, r.bottom - (t.siyah ? 22 : 26), r.right, r.bottom - 4};
  SelectObject(dc, g_fTus);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, yazi);
  DrawTextW(dc, t.tusEtiketi, -1, &yaziRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

  // Nota adi (tum beyaz tuslarin ust sol kosesi)
  if (!t.siyah) {
    RECT nRc{r.left + 6, r.top + 6, r.right - 2, r.top + 22};
    SelectObject(dc, g_fNot);
    SetTextColor(dc, basili ? RGB(72, 52, 18) : RGB(128, 122, 110));
    DrawTextW(dc, t.notaAdi, -1, &nRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
  }
}

static void KutuCiz(HDC dc, const RECT& r, COLORREF dolgu, COLORREF kenar) {
  HBRUSH br = CreateSolidBrush(dolgu);
  FillRect(dc, &r, br);
  DeleteObject(br);
  HPEN kalem = CreatePen(PS_SOLID, 1, kenar);
  HPEN eskiKalem = static_cast<HPEN>(SelectObject(dc, kalem));
  HBRUSH eskiFirca = static_cast<HBRUSH>(SelectObject(dc, GetStockObject(NULL_BRUSH)));
  Rectangle(dc, r.left, r.top, r.right, r.bottom);
  SelectObject(dc, eskiFirca);
  SelectObject(dc, eskiKalem);
  DeleteObject(kalem);
}

static void ButonCiz(HDC dc, const RECT& r, const wchar_t* metin, bool aktif, bool pasif) {
  const COLORREF dolgu = pasif ? C_UST : (aktif ? C_VURGU : C_KONTROL);
  const COLORREF kenar = pasif ? C_CIZGI : (aktif ? C_VURGU : C_KONTROL_KENAR);
  const COLORREF yazi = pasif ? RGB(72, 80, 94) : (aktif ? RGB(35, 27, 10) : C_METIN);
  KutuCiz(dc, r, dolgu, kenar);
  SelectObject(dc, g_fTus);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, yazi);
  RECT y = r;
  DrawTextW(dc, metin, -1, &y, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static void SurgeCiz(HDC dc, int idx, const wchar_t* etiket, float t) {
  const RECT& alan = g_rcSlider[idx];
  const float tt = static_cast<float>(jsu::Kis(static_cast<double>(t), 0.0, 1.0));

  RECT rl{alan.left, alan.top, alan.right, alan.top + 16};
  SelectObject(dc, g_fEtiket);
  SetTextColor(dc, C_SOLUK);
  DrawTextW(dc, etiket, -1, &rl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

  const int yuzde = static_cast<int>(std::lround(tt * 100.0f));
  wchar_t val[8];
  int p = 0;
  if (yuzde >= 100) {
    val[p++] = L'1'; val[p++] = L'0'; val[p++] = L'0';
  } else {
    if (yuzde >= 10) val[p++] = static_cast<wchar_t>(L'0' + yuzde / 10);
    val[p++] = static_cast<wchar_t>(L'0' + yuzde % 10);
  }
  val[p++] = L'%';
  val[p] = 0;
  SelectObject(dc, g_fAlt);
  SetTextColor(dc, C_METIN);
  DrawTextW(dc, val, -1, &rl, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

  const int x0 = alan.left + 7, x1 = alan.right - 7;
  const int cy = alan.top + 28;
  RECT ray{x0, cy - 2, x1, cy + 2};
  HBRUSH br = CreateSolidBrush(C_CIZGI);
  FillRect(dc, &ray, br);
  DeleteObject(br);
  const int kx = x0 + static_cast<int>(std::lround(tt * (x1 - x0)));
  RECT dolu{x0, cy - 2, kx, cy + 2};
  br = CreateSolidBrush(C_VURGU);
  FillRect(dc, &dolu, br);
  DeleteObject(br);

  const int rad = 6;
  HBRUSH topuz = CreateSolidBrush(C_VURGU);
  HPEN kalem = CreatePen(PS_SOLID, 1, C_ARKA);
  HBRUSH eskiF = static_cast<HBRUSH>(SelectObject(dc, topuz));
  HPEN eskiP = static_cast<HPEN>(SelectObject(dc, kalem));
  Ellipse(dc, kx - rad, cy - rad, kx + rad + 1, cy + rad + 1);
  SelectObject(dc, eskiF);
  SelectObject(dc, eskiP);
  DeleteObject(topuz);
  DeleteObject(kalem);
}

static void VuCiz(HDC dc, const RECT& r, float deger) {
  KutuCiz(dc, r, C_KONTROL, C_CIZGI);
  const float d = static_cast<float>(jsu::Kis(static_cast<double>(deger), 0.0, 1.0));
  const float seviye = std::sqrt(d);
  const int icYuk = (r.bottom - r.top) - 2;
  const int dolguH = static_cast<int>(std::lround(seviye * icYuk));
  if (dolguH > 0) {
    RECT dr{r.left + 1, r.bottom - 1 - dolguH, r.right - 1, r.bottom - 1};
    HBRUSH br = CreateSolidBrush(deger > 0.92f ? RGB(240, 122, 84) : C_VURGU);
    FillRect(dc, &dr, br);
    DeleteObject(br);
  }
}

static void Ciz(HDC dc, const RECT& istemci) {
  const int W = istemci.right;

  HBRUSH arka = CreateSolidBrush(C_ARKA);
  FillRect(dc, &istemci, arka);
  DeleteObject(arka);

  // Ust baslik seridi
  RECT ustRc{0, 0, W, UST_YUKSEKLIK};
  HBRUSH ustFirca = CreateSolidBrush(C_UST);
  FillRect(dc, &ustRc, ustFirca);
  DeleteObject(ustFirca);
  RECT cizgi{0, UST_YUKSEKLIK, W, UST_YUKSEKLIK + 1};
  HBRUSH cizgiFirca = CreateSolidBrush(C_CIZGI);
  FillRect(dc, &cizgi, cizgiFirca);
  DeleteObject(cizgiFirca);

  SetBkMode(dc, TRANSPARENT);

  // Baslik
  SelectObject(dc, g_fBaslik);
  SetTextColor(dc, C_METIN);
  RECT baslikRc{26, 6, 224, 42};
  DrawTextW(dc, L"JSU-PIANO", -1, &baslikRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
  RECT nokta{26, 46, 84, 49};
  HBRUSH vurgu = CreateSolidBrush(C_VURGU);
  FillRect(dc, &nokta, vurgu);
  DeleteObject(vurgu);

  // Oktav kaydirma: < C4 >
  ButonCiz(dc, g_rcOctAsagi, L"<", false, g_temelNota <= TEMEL_MIN);
  {
    wchar_t oct[4];
    const int ok = g_temelNota / 12 - 1;
    oct[0] = L'C';
    oct[1] = static_cast<wchar_t>(L'0' + ok);
    oct[2] = 0;
    SelectObject(dc, g_fTus);
    SetTextColor(dc, C_METIN);
    RECT ro = g_rcOctEtiket;
    DrawTextW(dc, oct, -1, &ro, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  }
  ButonCiz(dc, g_rcOctYukari, L">", false, g_temelNota >= TEMEL_MAX);

  // Sustain butonu (aktifken amber)
  const bool sustainAcik = g_motor.sustain();
  ButonCiz(dc, g_rcSustain, L"SUSTAIN", sustainAcik, false);

  // Ses modu butonlari: GRAND / FELT / E-PIANO
  {
    static const wchar_t* const MOD_ADLARI[3] = {L"GRAND", L"FELT", L"E-PIANO"};
    const int aktifMod = g_motor.sesModu();
    for (int i = 0; i < 3; ++i)
      ButonCiz(dc, g_rcMod[i], MOD_ADLARI[i], i == aktifMod, false);
  }

  // Mini metronom: METRO + BPM etiketi
  ButonCiz(dc, g_rcMetro, L"METRO", g_metroAcik, false);
  {
    wchar_t bpmYazi[16];
    IntYazW(g_bpm, bpmYazi);
    wcscat(bpmYazi, L" BPM");
    KutuCiz(dc, g_rcBpm, C_KONTROL, C_KONTROL_KENAR);
    SelectObject(dc, g_fTus);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, C_METIN);
    RECT rb = g_rcBpm;
    DrawTextW(dc, bpmYazi, -1, &rb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
  }

  // Dosya / Cal-Dur
  ButonCiz(dc, g_rcDosya, L"DOSYA", false, false);
  ButonCiz(dc, g_rcCal, g_caliyor ? L"DUR" : L"ÇAL", g_caliyor, false);

  // Sag ust: ince stereo VU metre + calan nota / HAZIR
  const int vuX = W - 180;
  RECT vuL{vuX, 12, vuX + 7, 44};
  RECT vuR{vuX + 11, 12, vuX + 18, 44};
  VuCiz(dc, vuL, g_vuL);
  VuCiz(dc, vuR, g_vuR);

  int calanNota = -1;
  for (int m = g_temelNota + 24; m >= g_temelNota; --m) {
    if (TusBasiliMi(m)) { calanNota = m; break; }
  }
  wchar_t durum[32];
  if (!g_sesHazir) {
    wcscpy(durum, L"YOK");
  } else if (calanNota >= 0) {
    jsu::NotaAdiYaz(calanNota, durum, 32);
  } else {
    wcscpy(durum, L"—");
  }
  SelectObject(dc, g_fBaslik);
  SetTextColor(dc, calanNota >= 0 ? C_VURGU : C_SOLUK);
  RECT durumRc{vuX + 30, 4, W - 26, 38};
  DrawTextW(dc, durum, -1, &durumRc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
  SelectObject(dc, g_fAlt);
  SetTextColor(dc, C_SOLUK);
  RECT durumAlt{vuX + 30, 36, W - 26, 52};
  DrawTextW(dc, calanNota >= 0 ? L"ÇALAN NOTA" : L"HAZIR", -1, &durumAlt,
            DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

  // Ipucu satiri
  SelectObject(dc, g_fAlt);
  SetTextColor(dc, C_SOLUK);
  RECT ipucuRc{26, 52, W - 380, 70};
  DrawTextW(dc,
            L"Z S X D C V G B H N J M / Q 2 W 3 E R 5 T 6 Y 7 U I · ←→ oktav · Space sustain · Esc panic · Shift/Ctrl hız",
            -1, &ipucuRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

  // Sag: dosya / calma durumu
  {
    wchar_t durum2[160];
    if (g_caliyor) {
      wchar_t sayi[16];
      wcscpy(durum2, L"Çalıyor ");
      const int gosterim = static_cast<int>(g_adim < g_dizi.size() ? g_adim + 1 : g_dizi.size());
      IntYazW(gosterim, sayi);
      wcscat(durum2, sayi);
      wcscat(durum2, L"/");
      IntYazW(static_cast<int>(g_dizi.size()), sayi);
      wcscat(durum2, sayi);
      if (g_diziAd[0]) { wcscat(durum2, L" · "); wcscat(durum2, g_diziAd); }
    } else if (!g_dizi.empty()) {
      wcscpy(durum2, g_diziAd[0] ? g_diziAd : L"şarkı");
      wcscat(durum2, L" · ");
      wchar_t sayi[16];
      IntYazW(static_cast<int>(g_dizi.size()), sayi);
      wcscat(durum2, sayi);
      wcscat(durum2, L" adım");
    } else {
      wcscpy(durum2, L"şarkı yok (DOSYA)");
    }
    SelectObject(dc, g_fAlt);
    SetTextColor(dc, g_caliyor ? C_VURGU : C_SOLUK);
    RECT durum2Rc{W - 370, 52, W - 26, 70};
    DrawTextW(dc, durum2, -1, &durum2Rc,
              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
  }

  // 3 surgu: SES, REVERB, PARLAKLIK
  SurgeCiz(dc, 0, L"SES", g_sesDeger);
  SurgeCiz(dc, 1, L"REVERB", g_reverbDeger);
  SurgeCiz(dc, 2, L"PARLAKLIK", g_parlaklikDeger);

  // Klavye cercevesi
  RECT cerceve{g_klavyeRc.left - 2, g_klavyeRc.top - 2,
               g_klavyeRc.right + 2, g_klavyeRc.bottom + 2};
  HBRUSH cerceveFirca = CreateSolidBrush(C_CIZGI);
  FillRect(dc, &cerceve, cerceveFirca);
  DeleteObject(cerceveFirca);

  // Once beyaz tuslar
  for (int i = 0; i < 25; ++i) {
    const PiyanoTus& t = g_tuslar[i];
    if (!t.siyah) TusCiz(dc, t, TusBasiliMi(t.midi));
  }
  // Sonra siyah tuslar
  for (int i = 0; i < 25; ++i) {
    const PiyanoTus& t = g_tuslar[i];
    if (t.siyah) TusCiz(dc, t, TusBasiliMi(t.midi));
  }
}

static void FontlariOlustur() {
  g_fBaslik = CreateFontW(-27, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  g_fAlt = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  g_fTus = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  g_fNot = CreateFontW(-10, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  g_fEtiket = CreateFontW(-11, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

// Odak kaybinda calan kullanici notalarini birakir (sustain durumuna dokunmaz)
static void TuslariBirak() {
  for (int vk = 0; vk < 256; ++vk) {
    if (g_tusNota[vk] != 0) {
      const int midi = g_tusNota[vk];
      g_tusNota[vk] = 0;
      NotaBirak(midi);
    }
  }
  if (g_fareNota >= 0) {
    NotaBirak(g_fareNota);
    g_fareNota = -1;
  }
  g_surukleSlider = -1;
}

// ESC: tum sesleri sustur, sustain'i kapat, basili tus durumunu sifirla
static void PanikYap() {
  for (int i = 0; i < 128; ++i) g_basiliSayac[i] = 0;
  for (int vk = 0; vk < 256; ++vk) g_tusNota[vk] = 0;
  g_fareNota = -1;
  g_surukleSlider = -1;
  g_motor.panik();
  g_kirli = true;
}

// ---------------------------------------------------------------------
//  Metin dosyasindan sequencer + mini metronom
//  Format: boslukla ayrilmis notalar ("C4", "F#4"), "-" bekleme,
//  "C4+E4+G4" akor, "|" ozel ayrac (yok sayilir), ";" yorum satiri.
// ---------------------------------------------------------------------
static int NotaCoz(const std::string& t) {
  if (t.size() < 2) return -1;
  char c = t[0];
  if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  int yarim;
  switch (c) {
    case 'C': yarim = 0; break;
    case 'D': yarim = 2; break;
    case 'E': yarim = 4; break;
    case 'F': yarim = 5; break;
    case 'G': yarim = 7; break;
    case 'A': yarim = 9; break;
    case 'B': yarim = 11; break;
    default: return -1;
  }
  size_t i = 1;
  if (i < t.size() && t[i] == '#') { ++yarim; ++i; }
  if (i >= t.size()) return -1;
  int oktav = 0;
  bool rakam = false;
  while (i < t.size() && t[i] >= '0' && t[i] <= '9') {
    oktav = oktav * 10 + (t[i] - '0');
    if (oktav > 9) return -1;
    rakam = true;
    ++i;
  }
  if (!rakam || i != t.size()) return -1;
  return (oktav + 1) * 12 + yarim;
}

static void SarkiDurdur() {
  for (int i = 0; i < g_seqCalanSayi; ++i) NotaBirak(g_seqCalan[i]);
  g_seqCalanSayi = 0;
  g_caliyor = false;
  g_adim = 0;
  g_sonrakiAdim = 0;
  g_kirli = true;
}

static bool SarkiOku(const wchar_t* yol, bool sessiz) {
  FILE* f = _wfopen(yol, L"rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long boy = ftell(f);
  if (boy < 0) boy = 0;
  if (boy > 512 * 1024) boy = 512 * 1024;
  fseek(f, 0, SEEK_SET);
  std::string icerik;
  icerik.resize(static_cast<size_t>(boy));
  size_t okunan = 0;
  if (boy > 0) okunan = fread(&icerik[0], 1, static_cast<size_t>(boy), f);
  fclose(f);
  icerik.resize(okunan);

  // Notepad uyumlulugu: UTF-8 BOM ve UTF-16LE/BE metinleri sadelestir
  if (icerik.size() >= 3 && static_cast<unsigned char>(icerik[0]) == 0xEF &&
      static_cast<unsigned char>(icerik[1]) == 0xBB &&
      static_cast<unsigned char>(icerik[2]) == 0xBF) {
    icerik.erase(0, 3);
  } else if (icerik.size() >= 2 && static_cast<unsigned char>(icerik[0]) == 0xFF &&
             static_cast<unsigned char>(icerik[1]) == 0xFE) {
    std::string donus;
    donus.reserve(icerik.size() / 2);
    for (size_t p = 2; p + 1 < icerik.size(); p += 2) {
      const unsigned char lo = static_cast<unsigned char>(icerik[p]);
      donus.push_back(lo == 0 ? '\n' : static_cast<char>(lo));
    }
    icerik.swap(donus);
  } else if (icerik.size() >= 2 && static_cast<unsigned char>(icerik[0]) == 0xFE &&
             static_cast<unsigned char>(icerik[1]) == 0xFF) {
    std::string donus;
    donus.reserve(icerik.size() / 2);
    for (size_t p = 2; p + 1 < icerik.size(); p += 2) {
      const unsigned char hi = static_cast<unsigned char>(icerik[p]);
      donus.push_back(hi == 0 ? '\n' : static_cast<char>(hi));
    }
    icerik.swap(donus);
  }

  std::vector<DiziAdim> yeni;
  size_t pos = 0;
  while (pos < icerik.size()) {
    size_t le = icerik.find('\n', pos);
    if (le == std::string::npos) le = icerik.size();
    std::string satir = icerik.substr(pos, le - pos);
    pos = le + 1;
    const size_t nok = satir.find(';');
    if (nok != std::string::npos) satir.resize(nok);
    size_t i = 0;
    while (i < satir.size()) {
      while (i < satir.size() && static_cast<unsigned char>(satir[i]) <= ' ') ++i;
      size_t j = i;
      while (j < satir.size() && static_cast<unsigned char>(satir[j]) > ' ') ++j;
      if (j <= i) break;
      std::string tok = satir.substr(i, j - i);
      i = j;
      if (tok == "|" || tok == "||") continue;
      if (tok == "-" || tok == "_") { yeni.push_back(DiziAdim{}); continue; }
      DiziAdim ad;
      bool gecerli = false;
      size_t a = 0;
      while (a <= tok.size()) {
        size_t b = tok.find('+', a);
        if (b == std::string::npos) b = tok.size();
        if (b > a) {
          int midi = NotaCoz(tok.substr(a, b - a));
          if (midi >= 21 && midi <= 108) {
            bool var = false;
            for (int q = 0; q < ad.sayi; ++q) if (ad.nota[q] == midi) { var = true; break; }
            if (!var && ad.sayi < 8) ad.nota[ad.sayi++] = static_cast<uint8_t>(midi);
            gecerli = true;
          }
        }
        if (b >= tok.size()) break;
        a = b + 1;
      }
      if (gecerli) yeni.push_back(ad);
    }
  }
  if (yeni.empty()) {
    if (!sessiz) MessageBeep(MB_ICONWARNING);
    return false;
  }

  SarkiDurdur();
  g_dizi.swap(yeni);
  const wchar_t* taban = yol;
  for (const wchar_t* p = yol; *p; ++p)
    if (*p == L'\\' || *p == L'/') taban = p + 1;
  int k = 0;
  while (taban[k] && k < 95) { g_diziAd[k] = taban[k]; ++k; }
  g_diziAd[k] = 0;
  g_kirli = true;
  return true;
}

static bool VarsayilanSarkiYukle(bool sessiz) {
  wchar_t modul[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, modul, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    int son = -1;
    for (DWORD i = 0; i < n; ++i)
      if (modul[i] == L'\\' || modul[i] == L'/') son = static_cast<int>(i);
    if (son >= 0) {
      wchar_t tam[MAX_PATH];
      int p = 0;
      for (int i = 0; i <= son && p < MAX_PATH - 1; ++i) tam[p++] = modul[i];
      const wchar_t* ek = L"sarki.txt";
      for (int i = 0; ek[i] && p < MAX_PATH - 1; ++i) tam[p++] = ek[i];
      tam[p] = 0;
      if (SarkiOku(tam, sessiz)) return true;
    }
  }
  return SarkiOku(L"sarki.txt", sessiz);
}

static void DosyaSec(HWND hwnd) {
  wchar_t dosya[MAX_PATH];
  dosya[0] = 0;
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = hwnd;
  ofn.lpstrFilter = L"Metin dosyaları (*.txt)\0*.txt\0Tüm dosyalar (*.*)\0*.*\0";
  ofn.lpstrFile = dosya;
  ofn.nMaxFile = MAX_PATH;
  ofn.lpstrTitle = L"Şarkı dosyası seç";
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
  ofn.lpstrDefExt = L"txt";
  if (GetOpenFileNameW(&ofn)) {
    if (!SarkiOku(dosya, false)) MessageBeep(MB_ICONWARNING);
    g_kirli = true;
  }
}

static void SarkiOktaviniSec() {
  if (g_dizi.empty()) return;
  auto kapsam = [](const std::vector<DiziAdim>& d, int base) {
    int k = 0;
    for (const DiziAdim& a : d)
      for (int i = 0; i < a.sayi; ++i)
        if (a.nota[i] >= base && a.nota[i] <= base + 24) ++k;
    return k;
  };
  int enIyiKapsam = 0;
  for (int base = TEMEL_MIN; base <= TEMEL_MAX; base += 12) {
    const int k = kapsam(g_dizi, base);
    if (k > enIyiKapsam) enIyiKapsam = k;
  }
  if (kapsam(g_dizi, g_temelNota) == enIyiKapsam) return;  // mevcut gorunum yeterli
  // Ayni kapsamda birden fazla oktav varsa C4'e (60) en yakin olani sec
  int enIyi = 60;
  int enIyiUzak = 999;
  for (int base = TEMEL_MIN; base <= TEMEL_MAX; base += 12) {
    if (kapsam(g_dizi, base) != enIyiKapsam) continue;
    const int uzak = base > 60 ? base - 60 : 60 - base;
    if (uzak < enIyiUzak) { enIyiUzak = uzak; enIyi = base; }
  }
  if (enIyi != g_temelNota) OktavDegistir(g_hwnd, enIyi);
}

static void AdimTetikle(size_t idx) {
  for (int i = 0; i < g_seqCalanSayi; ++i) NotaBirak(g_seqCalan[i]);
  g_seqCalanSayi = 0;
  if (idx >= g_dizi.size()) return;
  const DiziAdim& a = g_dizi[idx];
  if (a.sayi > 0) {
    bool gorunur = false;
    for (int i = 0; i < a.sayi; ++i)
      if (a.nota[i] >= g_temelNota && a.nota[i] <= g_temelNota + 24) { gorunur = true; break; }
    if (!gorunur) {
      int enIyi = g_temelNota, enIyiKapsam = -1;
      for (int base = TEMEL_MIN; base <= TEMEL_MAX; base += 12) {
        int kapsam = 0;
        for (int i = 0; i < a.sayi; ++i)
          if (a.nota[i] >= base && a.nota[i] <= base + 24) ++kapsam;
        const int uzak = base > g_temelNota ? base - g_temelNota : g_temelNota - base;
        const int enIyiUzak = enIyi > g_temelNota ? enIyi - g_temelNota : g_temelNota - enIyi;
        if (kapsam > enIyiKapsam || (kapsam == enIyiKapsam && uzak < enIyiUzak)) {
          enIyiKapsam = kapsam;
          enIyi = base;
        }
      }
      if (enIyi != g_temelNota) OktavDegistir(g_hwnd, enIyi);
    }
  }
  for (int i = 0; i < a.sayi && i < 8; ++i) {
    g_seqCalan[g_seqCalanSayi++] = a.nota[i];
    NotaBas(a.nota[i], 100);
  }
  g_kirli = true;
}

static void SarkiCalDurdur() {
  if (g_caliyor) {
    SarkiDurdur();
    return;
  }
  if (g_dizi.empty()) {
    VarsayilanSarkiYukle(true);
    if (g_dizi.empty()) { g_kirli = true; return; }
  }
  SarkiOktaviniSec();
  g_adim = 0;
  g_seqCalanSayi = 0;
  g_caliyor = true;
  const uint64_t simdi = GetTickCount64();
  g_sonrakiAdim = simdi;
  if (g_metroAcik) {
    // Metronom acikken ilk vurgu ilk notayla ayni anda gelsin
    g_metroVurus = 0;
    g_sonrakiMetro = simdi;
  }
  g_kirli = true;
}

static void BpmDegistir() {
  int sira = 0;
  for (int i = 0; i < 4; ++i) if (BPM_SECENEKLERI[i] == g_bpm) { sira = i; break; }
  sira = (sira + 1) % 4;
  g_bpm = BPM_SECENEKLERI[sira];
  const uint64_t simdi = GetTickCount64();
  const uint64_t adimMs = static_cast<uint64_t>(60000 / g_bpm);
  if (g_metroAcik) {
    g_metroVurus = 0;
    g_sonrakiMetro = simdi + adimMs;
  }
  if (g_caliyor) {
    const uint64_t sinir = simdi + adimMs;
    if (g_sonrakiAdim > sinir) g_sonrakiAdim = sinir;
  }
  g_kirli = true;
}

static void ZamanlayiciTik() {
  const uint64_t simdi = GetTickCount64();
  const uint64_t adimMs = static_cast<uint64_t>(60000 / g_bpm);
  if (g_metroAcik) {
    if (g_sonrakiMetro == 0) g_sonrakiMetro = simdi;
    if (simdi >= g_sonrakiMetro) {
      g_motor.metronomTik((g_metroVurus % 4) == 0);
      g_metroVurus = (g_metroVurus + 1) % 4;
      g_sonrakiMetro += adimMs;
      if (g_sonrakiMetro <= simdi) g_sonrakiMetro = simdi + adimMs;
    }
  }
  if (g_caliyor) {
    if (g_sonrakiAdim == 0) g_sonrakiAdim = simdi;
    if (simdi >= g_sonrakiAdim) {
      if (g_adim < g_dizi.size()) {
        AdimTetikle(g_adim);
        ++g_adim;
        g_sonrakiAdim += adimMs;
        if (g_sonrakiAdim <= simdi) g_sonrakiAdim = simdi + adimMs;
      } else {
        SarkiDurdur();
      }
    }
  }
}

static LRESULT CALLBACK PencereYordami(HWND hwnd, UINT mesaj, WPARAM wp, LPARAM lp) {
  switch (mesaj) {
    case WM_CREATE:
      g_hwnd = hwnd;
      FontlariOlustur();
      SetTimer(hwnd, 1, 30, nullptr);
      SetTimer(hwnd, 2, 10, nullptr);
      VarsayilanSarkiYukle(true);
      return 0;

    case WM_GETMINMAXINFO: {
      MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lp);
      RECT iz{0, 0, 1120, 420};
      AdjustWindowRectEx(&iz, WS_OVERLAPPEDWINDOW, FALSE, 0);
      mmi->ptMinTrackSize.x = iz.right - iz.left;
      mmi->ptMinTrackSize.y = iz.bottom - iz.top;
      return 0;
    }

    case WM_SIZE:
      YerlesimKur(hwnd);
      ArkaTamponKur(hwnd);
      g_kirli = true;
      return 0;

    case WM_ERASEBKGND:
      return 1;

    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      if (g_arkaDc) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        Ciz(g_arkaDc, rc);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, g_arkaDc, 0, 0, SRCCOPY);
      }
      EndPaint(hwnd, &ps);
      g_kirli = false;
      return 0;
    }

    case WM_TIMER: {
      if (wp == 2) { ZamanlayiciTik(); return 0; }
      const float pL = g_tepeL.load(std::memory_order_relaxed);
      const float pR = g_tepeR.load(std::memory_order_relaxed);
      g_vuL = pL > g_vuL * 0.85f ? pL : g_vuL * 0.85f;
      g_vuR = pR > g_vuR * 0.85f ? pR : g_vuR * 0.85f;
      if (g_vuL < 0.001f) {
        if (g_vuL > 0.0f) g_kirli = true;
        g_vuL = 0.0f;
      }
      if (g_vuR < 0.001f) {
        if (g_vuR > 0.0f) g_kirli = true;
        g_vuR = 0.0f;
      }
      if (g_kirli || g_motor.aktifSes() > 0 || g_vuL > 0.0f || g_vuR > 0.0f ||
          g_surukleSlider >= 0)
        InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_LBUTTONDOWN: {
      int x = static_cast<short>(LOWORD(lp));
      int y = static_cast<short>(HIWORD(lp));
      // Ust bar kontrolleri
      for (int i = 0; i < 3; ++i) {
        if (NoktaIcinde(g_rcSlider[i], x, y)) {
          g_surukleSlider = i;
          SetCapture(hwnd);
          SliderDegerUygula(i, x);
          return 0;
        }
      }
      if (NoktaIcinde(g_rcSustain, x, y)) {
        g_motor.sustainAyarla(!g_motor.sustain());
        g_kirli = true;
        return 0;
      }
      if (NoktaIcinde(g_rcOctAsagi, x, y)) {
        OktavDegistir(hwnd, g_temelNota - 12);
        return 0;
      }
      if (NoktaIcinde(g_rcOctYukari, x, y)) {
        OktavDegistir(hwnd, g_temelNota + 12);
        return 0;
      }
      // Ses modu butonlari
      for (int i = 0; i < 3; ++i) {
        if (NoktaIcinde(g_rcMod[i], x, y)) {
          g_motor.sesModuAyarla(i);
          g_kirli = true;
          return 0;
        }
      }
      // Metronom ve BPM
      if (NoktaIcinde(g_rcMetro, x, y)) {
        g_metroAcik = !g_metroAcik;
        g_metroVurus = 0;
        g_sonrakiMetro = g_metroAcik ? GetTickCount64() : 0;
        g_kirli = true;
        return 0;
      }
      if (NoktaIcinde(g_rcBpm, x, y)) {
        BpmDegistir();
        return 0;
      }
      // Dosya / Cal-Dur
      if (NoktaIcinde(g_rcDosya, x, y)) {
        DosyaSec(hwnd);
        return 0;
      }
      if (NoktaIcinde(g_rcCal, x, y)) {
        SarkiCalDurdur();
        return 0;
      }
      // Piyano tuslari
      int midi = TusBul(x, y);
      if (midi >= 0) {
        // Tusun ustune basmak daha yumusak, altina basmak daha yuksek ses
        for (int i = 0; i < 25; ++i) {
          const PiyanoTus& t = g_tuslar[i];
          if (t.midi == midi) {
            double derinlik = static_cast<double>(y - t.rc.top) /
                              std::max(1, static_cast<int>(t.rc.bottom - t.rc.top));
            int hiz = 45 + static_cast<int>(jsu::Kis(derinlik, 0.0, 1.0) * 78.0);
            SetCapture(hwnd);
            g_fareNota = midi;
            NotaBas(midi, hiz);
            break;
          }
        }
      }
      return 0;
    }

    case WM_MOUSEMOVE: {
      int x = static_cast<short>(LOWORD(lp));
      int y = static_cast<short>(HIWORD(lp));
      if (g_surukleSlider >= 0) {
        SliderDegerUygula(g_surukleSlider, x);
        return 0;
      }
      if (g_fareNota >= 0) {
        int midi = TusBul(x, y);
        if (midi != g_fareNota) {
          int eski = g_fareNota;
          g_fareNota = -1;
          NotaBirak(eski);
          if (midi >= 0) {
            int hiz = 90;
            for (int i = 0; i < 25; ++i) {
              const PiyanoTus& t = g_tuslar[i];
              if (t.midi == midi) {
                double derinlik = static_cast<double>(y - t.rc.top) /
                                  std::max(1, static_cast<int>(t.rc.bottom - t.rc.top));
                hiz = 45 + static_cast<int>(jsu::Kis(derinlik, 0.0, 1.0) * 78.0);
                break;
              }
            }
            g_fareNota = midi;
            NotaBas(midi, hiz);
          }
        }
      }
      return 0;
    }

    case WM_LBUTTONUP:
      if (g_surukleSlider >= 0) {
        g_surukleSlider = -1;
        g_kirli = true;
        ReleaseCapture();
        return 0;
      }
      if (g_fareNota >= 0) {
        NotaBirak(g_fareNota);
        g_fareNota = -1;
      }
      ReleaseCapture();
      return 0;

    case WM_CAPTURECHANGED:
      if (g_surukleSlider >= 0) {
        g_surukleSlider = -1;
        g_kirli = true;
      }
      if (g_fareNota >= 0) {
        NotaBirak(g_fareNota);
        g_fareNota = -1;
      }
      return 0;

    case WM_KEYDOWN: {
      if (lp & (1 << 30)) return 0;  // otomatik tekrar
      if (wp == VK_LEFT) { OktavDegistir(hwnd, g_temelNota - 12); return 0; }
      if (wp == VK_RIGHT) { OktavDegistir(hwnd, g_temelNota + 12); return 0; }
      if (wp == VK_SPACE) {
        g_motor.sustainAyarla(!g_motor.sustain());
        g_kirli = true;
        return 0;
      }
      if (wp == VK_ESCAPE) {
        SarkiDurdur();
        g_metroAcik = false;
        g_sonrakiMetro = 0;
        PanikYap();
        return 0;
      }
      int midi = -1;
      for (const auto& e : ESLEME) {
        if (e.vk == static_cast<int>(wp)) { midi = g_temelNota + e.offset; break; }
      }
      if (midi >= 21 && midi <= 108) {
        if (wp < 256 && g_tusNota[wp] == 0) {
          g_tusNota[wp] = midi;
          const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
          const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
          NotaBas(midi, KlavyeHizi(shift, ctrl));
        }
      }
      return 0;
    }

    case WM_KEYUP: {
      if (wp < 256 && g_tusNota[wp] != 0) {
        int midi = g_tusNota[wp];
        g_tusNota[wp] = 0;
        NotaBirak(midi);
      }
      return 0;
    }

    case WM_KILLFOCUS:
      TuslariBirak();
      return 0;

    case WM_DESTROY:
      KillTimer(hwnd, 1);
      KillTimer(hwnd, 2);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, mesaj, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
  SetProcessDPIAware();
  timeBeginPeriod(1);

  g_motor.sesAyarla(g_sesDeger);
  g_motor.reverbAyarla(g_reverbDeger);
  g_motor.parlaklikAyarla(0.5f + g_parlaklikDeger);
  g_sesHazir = SesBaslat();

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = PencereYordami;
  wc.hInstance = hInst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = L"JsuPianoSinifi";
  RegisterClassExW(&wc);

  RECT rc{0, 0, 1120, 480};
  AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
  const int pW = rc.right - rc.left;
  const int pH = rc.bottom - rc.top;
  const int ekranW = GetSystemMetrics(SM_CXSCREEN);
  const int ekranH = GetSystemMetrics(SM_CYSCREEN);

  HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"JSU-Piano", WS_OVERLAPPEDWINDOW,
                              (ekranW - pW) / 2, (ekranH - pH) / 2, pW, pH,
                              nullptr, nullptr, hInst, nullptr);
  ShowWindow(hwnd, nCmdShow);
  UpdateWindow(hwnd);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  SesDurdur();
  timeEndPeriod(1);
  if (g_arkaDc) { SelectObject(g_arkaDc, g_eskiBmp); DeleteDC(g_arkaDc); }
  if (g_arkaBmp) DeleteObject(g_arkaBmp);
  if (g_fBaslik) DeleteObject(g_fBaslik);
  if (g_fAlt) DeleteObject(g_fAlt);
  if (g_fTus) DeleteObject(g_fTus);
  if (g_fNot) DeleteObject(g_fNot);
  if (g_fEtiket) DeleteObject(g_fEtiket);
  return static_cast<int>(msg.wParam);
}
