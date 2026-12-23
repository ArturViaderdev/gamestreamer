// Corrección de deriva de reloj del audio.
//
// El vídeo lleva marcas de tiempo del reloj del sistema (CLOCK_MONOTONIC) y el
// audio cuenta muestras del reloj de la tarjeta de sonido. Los dos relojes
// nunca van exactamente igual (decenas de ppm), así que en emisiones largas el
// audio se adelantaría o se retrasaría poco a poco.
//
// AudioSync compara "cuánto audio hemos emitido" con "cuánto tiempo real ha
// pasado" y remuestrea MUY ligeramente para que la diferencia vuelva a cero.
//
// Para que no se oiga (el tono no puede "temblar"):
//  - la medida se filtra mucho: en ventanas de 2 s se toma el bloque que llegó
//    antes (los retrasos del planificador y de la latencia sólo suman ruido) y
//    luego una media de ~16 s;
//  - la corrección es pequeña (como mucho ±0,1 %, la deriva real son decenas de
//    ppm) y cambia despacio (≤ 40 ppm por segundo), nunca a saltos;
//  - un desfase grande de verdad (el sistema de sonido se ha atascado, una
//    suspensión...) se corrige de una vez con silencio o descartando audio, en
//    lugar de acelerar o frenar el sonido durante minutos.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

class AudioSync {
public:
    static constexpr double kRate = 48000.0;

    // in: 'frames' muestras estéreo intercaladas, recién leídas.
    // arrivalUs: instante (reloj del sistema, µs desde el inicio) en que llegaron.
    // Añade a 'out' las muestras corregidas (estéreo intercalado).
    void push(const float* in, int frames, int64_t arrivalUs, std::vector<float>& out) {
        if (!started_) {
            started_ = true;
            startUs_ = arrivalUs - (int64_t)(frames * 1e6 / kRate);   // la 1ª muestra se capturó antes
            winStartUs_ = arrivalUs;
            last_[0] = in[0];
            last_[1] = in[1];
        }
        // Desfase: audio emitido (incluyendo este bloque) frente a tiempo real.
        // >0: va por delante (sobra audio); <0: va por detrás (falta audio).
        const double emittedS = (outFrames_ + frames / step_) / kRate;
        const double realS = (arrivalUs - startUs_) / 1e6;
        const double d = emittedS - realS;
        winMax_ = std::max(winMax_, d);   // el bloque que llegó antes (menos ruido)

        // Desfase grande de verdad: corregir de golpe, sin tocar el tono
        if (d < -0.15 && nBlocks_ > 50) {   // falta audio: rellenar con silencio
            const int sil = (int)(-d * kRate);
            out.insert(out.end(), (size_t)sil * 2, 0.f);
            outFrames_ += sil;
            resetFilter(arrivalUs);
        } else if ((d > 0.15 || (dropping_ && d > 0.02)) && nBlocks_ > 50) {
            // sobra audio: descartar bloques enteros hasta quedar casi a la par
            dropping_ = true;
            last_[0] = in[(frames - 1) * 2];
            last_[1] = in[(frames - 1) * 2 + 1];
            resetFilter(arrivalUs);
            nBlocks_++;
            return;
        }
        dropping_ = false;
        nBlocks_++;

        if (arrivalUs - winStartUs_ >= 2000000 && winMax_ > -1e9) {
            drift_ = haveDrift_ ? drift_ + 0.125 * (winMax_ - drift_) : winMax_;   // media de ~16 s
            haveDrift_ = true;
            winMax_ = -1e18;
            winStartUs_ = arrivalUs;
            // corregir 1 ms de desfase con 50 ppm: ~20 s para recuperar 1 ms
            target_ = 1.0 + std::clamp(drift_ * 0.05, -0.001, 0.001);
        }
        // el paso cambia despacio: ≤ 1 ppm por bloque (~40 ppm/s)
        const double maxDelta = 1e-6;
        step_ += std::clamp(target_ - step_, -maxDelta, maxDelta);

        // Remuestreo lineal: posición fraccionaria sobre [last, in...]
        for (;;) {
            double p = pos_;
            int i = (int)std::floor(p);
            if (i + 1 > frames) break;   // necesitamos in[i] (i-1 es 'last' si i==0)
            double f = p - i;
            for (int c = 0; c < 2; c++) {
                float a = i == 0 ? last_[c] : in[(i - 1) * 2 + c];
                float b = in[i * 2 + c];
                out.push_back((float)(a + (b - a) * f));
            }
            outFrames_++;
            pos_ += step_;
        }
        pos_ -= frames;
        last_[0] = in[(frames - 1) * 2];
        last_[1] = in[(frames - 1) * 2 + 1];
    }

    // Marca de tiempo (en muestras desde el inicio del stream) de la próxima
    // muestra que se entregue
    int64_t startSamples() const { return (int64_t)std::llround(startUs_ * kRate / 1e6); }
    double driftMs() const { return drift_ * 1000.0; }
    double correctionPpm() const { return (step_ - 1.0) * 1e6; }

private:
    void resetFilter(int64_t now) {
        haveDrift_ = false;
        drift_ = 0;
        winMax_ = -1e18;
        winStartUs_ = now;
    }

    bool started_ = false;
    int64_t startUs_ = 0;
    double outFrames_ = 0;
    double pos_ = 0;
    double step_ = 1.0, target_ = 1.0;
    double drift_ = 0;
    bool haveDrift_ = false, dropping_ = false;
    double winMax_ = -1e18;
    int64_t winStartUs_ = 0;
    int64_t nBlocks_ = 0;
    float last_[2] = {0, 0};
};
