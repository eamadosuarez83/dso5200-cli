// SPDX-License-Identifier: GPL-2.0+
//
// See dso5200.h. The samplerate/gain/trigger arithmetic and the 10-bit sample
// unpacking below are ported near-verbatim from
// openhantek/src/hantekdso/hantekdsocontrol.cpp (getBestSamplerate,
// updateSamplerate, setGain, setOffset, setTriggerLevel, setChannelUsed,
// setTriggerSlope, setPretriggerPosition, getCaptureState, getSamples,
// convertRawDataToSamples, run()), specialized for the DSO-5200's fixed
// CSETTRIGGERORSAMPLERATE/ESETTRIGGERORSAMPLERATE/DSETBUFFER command set
// instead of the generic multi-model switch statements.
//
// One deliberate deviation from upstream: OpenHantek's setRecordTime() never
// actually calls getBestSamplerate() with the requested duration (it always
// passes downsampler=0, which pins the rate at the device maximum) - a latent
// bug in the original GUI, presumably masked there because the GUI mostly
// drives the equivalent setSamplerate() path instead. Since this tool's whole
// point is a working `timebase` command, doSetRecordTime() here follows
// setSamplerate()'s (correct) pattern instead of setRecordTime()'s.
//
// A second, bigger deviation found later by testing against real hardware: even with the above
// fix, changing `timebase` had NO effect on the real captured window - verified empirically
// (100us and 40ms requests produced byte-for-byte identical raw samples). The root cause was
// OpenHantek's own continuously-computed SamplerateFast/SamplerateSlow divider - ported faithfully
// from upstream - being silently ignored by the DSO-5200 for anything but a few coincidental
// values. The DSO-5200 only understands a fixed table of "magic" 16-bit SamplerateSlow constants;
// see kSlowTimebaseTable and doSetRecordTime()/applyTimebaseTableEntry() below for the fix and the
// two independent, hardware-tested sources (sigrok, github.com/Blokkendoos/HantekDSO) that
// corroborate the exact values.

#include "dso5200.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <sstream>

#include "protocol/states.h"
#include "usb/usbdevice.h"

using namespace Hantek;

namespace {
struct TimebaseEntry {
    uint8_t fast;
    uint16_t slow;
    double samplerate;  // muestreo REAL medido (ver el comentario de kSlowTimebaseTable)
};

// Muestreo de las entradas con fast=2: reloj de 100 MHz entre el divisor 2*(0x10000-slow)+2.
constexpr double fast2Rate(uint16_t slow) { return 100e6 / (2.0 * (0x10000 - slow) + 2.0); }

// Register values for CSETTRIGGERORSAMPLERATE (BulkSetSamplerate5200, opcode 0x0c) covering the
// DSO-5200's ~82us..1.6s timebase steps, small-buffer (10240-sample) variant. This replaces a
// continuously-computed divider that was found (empirically, against real hardware) to have NO
// effect on the actual captured window: requesting duration=100us and duration=40ms produced
// byte-for-byte identical raw samples. These exact values were cross-checked against two
// independent, hardware-tested reverse-engineered drivers - sigrok's hantek-dso and
// github.com/Blokkendoos/HantekDSO - which report byte-identical tables, confirming the DSO-5200
// only understands this fixed set of "magic" constants rather than an arbitrary divider.
//
// Also confirmed while investigating this: OpenHantek's own protocol docs (bulkcode.h) say the
// *combined* SETTRIGGERANDSAMPLERATE bulk command (opcode 0x01, used by HantekDSO's
// dsoSetTriggerAndSampleRate()) is only valid for MODEL_DSO2090/MODEL_DSO2150 - the DSO-5200/5200A
// need the *split* CSETTRIGGERORSAMPLERATE (0x0c, this table) + ESETTRIGGERORSAMPLERATE (0x0e,
// triggerCommand) pair instead, which is what this code already sent. So the fix here is only
// the register *values*, not the command framing.
//
// Second real bug found in these same values, much later, after the table above already produced
// the *correct* samplerate/window metadata: the `fast` column was 4 for every entry but the
// fastest (sigrok/HantekDSO both agree on that too - it's not those projects' fault, it turns out
// their own test coverage for the DSO-5200 specifically at slow timebases was thin). Even though
// `divider = 2*(0x10000-slow) + 4-fast` gives the mathematically identical divider whether you use
// (fast=4, slow=X) or (fast=2, slow=X+1), the real hardware is NOT indifferent to which pair you
// send - confirmed via a USB capture of the official Windows software, which always uses fast=2
// (fast=3 only shows up for a divider so large that fast=2 can't represent it with an integral
// slow value; this table's slowest entry doesn't reach that). Symptom with fast=4: capture state
// still reported READY well under half of the claimed window's real time (confirmed by timing
// wall-clock time from the `start` command to the first frame, not trusting the reported
// samplerate), and the buffer read back showed exactly one transition edge instead of the
// repeating cycles a periodic signal should produce - reproduced identically across all 12 entries
// of this table, with both an external signal generator and the scope's own CAL output, and ruled
// out as a buffer-rotation/indexing bug in this port by reading the raw device buffer without the
// trigger.point-based rotation (same result). Switching every entry from (4, X) to (2, X+1) fixed
// it completely: capture duration now scales properly with the requested window (a 1 kHz signal
// produces roughly window_ms cycles per capture, verified from ~0.25ms up to 1.6s), confirmed
// against both the external generator and CAL.
//
// Tercer fallo, MEDIDO el 30-nov-2026 con el generador ESP32 (cuadradas exactas de 25, 100 y
// 250 kHz, dispersión 0,00 %; ver docs/muestreo/README.md): el registro `fast` NO entra en la
// fórmula del divisor. Es un selector:
//   fast=3 -> 125 MS/s fijos (el máximo con dos canales; 250 MS/s en el modo de un canal)
//   fast=1 -> 100 MS/s fijos
//   fast=0 ->  50 MS/s fijos
//   fast=2 -> 100 MHz / (2*(0x10000-slow)+2), la única que usa `slow`
// La entrada {3, 0xFFFF} declaraba 33,33 MS/s pero muestreaba a 125: a 20 y 50 µs/div todos los
// tiempos salían 3,75 veces más largos (100 kHz se medía como 26,67 kHz). Por eso cada entrada
// lleva ahora su muestreo medido, en vez de calcularlo, y se añadieron 100, 50 y 25 MS/s.
// Como con fast=2 cualquier `slow` sigue la fórmula, se añadieron también 16,67, 10, 5 y 2 MS/s
// (ventanas de 0,61; 1,02; 2,05 y 5,12 ms) para que cada base de tiempo 1-2-5 de la GUI tenga una
// ventana que llene la pantalla (ver doSetRecordTime). Ordenada de la ventana más corta a la más larga.
constexpr TimebaseEntry kSlowTimebaseTable[] = {
    {3, 0xFFFF, 125e6},             {1, 0xFFFF, 100e6},             {0, 0xFFFF, 50e6},
    {2, 0xFFFF, fast2Rate(0xFFFF)}, {2, 0xFFFE, fast2Rate(0xFFFE)}, {2, 0xFFFD, fast2Rate(0xFFFD)},
    {2, 0xFFFC, fast2Rate(0xFFFC)}, {2, 0xFFF8, fast2Rate(0xFFF8)}, {2, 0xFFF7, fast2Rate(0xFFF7)},
    {2, 0xFFE9, fast2Rate(0xFFE9)}, {2, 0xFFE8, fast2Rate(0xFFE8)},
    {2, 0xFFCF, fast2Rate(0xFFCF)}, {2, 0xFF9D, fast2Rate(0xFF9D)},
    {2, 0xFF08, fast2Rate(0xFF08)}, {2, 0xFE0E, fast2Rate(0xFE0E)}, {2, 0xFC1A, fast2Rate(0xFC1A)},
    {2, 0xF63E, fast2Rate(0xF63E)}, {2, 0xEC7A, fast2Rate(0xEC7A)}, {2, 0xD8F2, fast2Rate(0xD8F2)},
};
constexpr unsigned kSlowTimebaseTableSize = sizeof(kSlowTimebaseTable) / sizeof(kSlowTimebaseTable[0]);
}  // namespace

// Real bug found testing against hardware, superseding the `gainId % 3` table below (kept in git
// history, not worth re-narrating here): the previous kGain[]/kVoltageLimit[] table came from the
// generic 8-bit-model formula and was never actually re-derived for this device from first
// principles. Direct hardware testing (rawgaintest debug command, see command_parser.cpp) against
// a real DSO-5200A found only 3 distinct analog gain states exist in total (not 9, and not the
// `gainId%3`-implied 0-2/3-5/6-8 grouping) - `below1V`/`below100mV` behave as a 2-bit "how many are
// set" gain-level selector, not two independent range thresholds, and the `gainBits` field written
// via BulkSetGain (kGain[].index) has *zero* measurable effect on amplitude (tested 0-3 at a fixed
// relay state) - it's left at 0 uniformly below since it does not appear to control front-end gain
// on this device.
//
// The 3 real hardware groups, by relay state and measured gain (raw ADC counts per real input
// volt, with a 2Vpp/1kHz reference signal, direct-connected except where noted):
//   below1V=0,below100mV=0 -> 2V/5V/10V   : ~22 counts/V  (direct)
//   below1V=1,below100mV=0 -> 200mV/500mV/1V : ~112 counts/V (direct)
//   below1V=1,below100mV=1 -> 20mV/50mV/100mV : ~690 counts/V (derived via the below1V=1,below100mV=0
//     group measured through the same x10 probe, ratio 228/37=6.16x - this cancels the probe's own
//     attenuation factor, so it doesn't depend on the probe actually being exactly 10x)
//
// Conversión a voltios (corregida 21-nov-2026, ver docs/PLAN_ESCALAS.md §2-§3). La fórmula
// heredada de OpenHantek, (raw/limit - offsetReal) * gainStep, trabaja en unidades de pantalla
// completa: gainStep en V/pantalla (por eso la tabla original era 0.16..80 V = 8 div x 20mV..10V),
// raw/limit y offsetReal en 0..1. Al pasar gainStep a V/div y limit a cuentasPorVolt*V/div (commits
// 0df2b29/c5d8ad9) las unidades dejaron de cuadrar: nunca se restaba la cuenta de reposo del ADC y
// la traza caía fuera de pantalla en casi todos los V/div. Modelo actual, con unidades explícitas:
//
//   volts = (raw - rawZero) / countsPerVolt[grupo]        (convertRawDataToSamples)
//   divisiones = volts / voltsPerDiv                      (lo hace el visor)
//
// La ganancia física solo depende del grupo (3 estados de relé); el V/div elegido solo cambia la
// división del visor, que es lo que hace la escala "matemática" dentro de cada grupo.
const Dso5200Control::GainStep Dso5200Control::kGain[9] = {
    {0, 0.02}, {0, 0.05}, {0, 0.1}, {0, 0.2}, {0, 0.5}, {0, 1.0}, {0, 2.0}, {0, 5.0}, {0, 10.0},
};

// Índice = gainID / 3. Relés de cada grupo físico.
const Dso5200Control::HwGroup Dso5200Control::kHwGroup[3] = {
    {true, true},   // 20 / 50 / 100 mV
    {true, false},  // 200 / 500 mV / 1 V
    {false, false}, // 2 / 5 / 10 V
};

// Cuentas del ADC por voltio real en la entrada, [canal][grupo]. MEDIDO 21-nov-2026 con la salida
// CAL del aparato (cuadrada 2 Vpp, 1 kHz), usando la amplitud entre niveles de meseta (`cal`):
//   grupo 1: CAL con sonda x1 (CH1 amp=223.3, CH2 222.9 cuentas) -> /2 V
//   grupo 2: CAL con sonda x1 (CH1 22.7, CH2 22.0)                -> /2 V  (resolución baja)
//   grupo 0: CAL con sonda x10 en grupo 0 y en grupo 1, cpv1 * cociente (CH1 220.8/23.0 = 9.61,
//            CH2 225.0/22.7 = 9.90); el cociente no depende del factor real de la sonda. ±2-3 %.
// Los relés son ~x10 por grupo. Los valores anteriores (690/112/22) venían de mediciones con la CAL
// saturando y una sonda sin caracterizar; 690 y 22 estaban mal (22 por un factor 2).
const double Dso5200Control::kCountsPerVolt[2][3] = {
    {1074.0, 111.7, 11.35}, // CH1
    {1103.0, 111.4, 11.0},  // CH2
};

// Ley DAC de offset -> cuenta del ADC con la entrada a 0 V: raw = slope*DAC + intercept. MEDIDA
// 21-nov-2026 con las entradas a GND, barriendo el DAC de punta a punta: es la MISMA recta en los
// tres grupos de relés (el offset se suma después de la etapa de ganancia), con residuos < 2 cuentas
// en 9 V/div x 2 canales. Fuera de ~[365, 3470] (CH1) / [500, 3770] (CH2) el ADC satura.
const double Dso5200Control::kTrigGain = 1.23;
const double Dso5200Control::kTrigOffsetCounts = 25.0;
const double Dso5200Control::kDacSlope[2] = {0.3290, 0.3128};
const double Dso5200Control::kDacIntercept[2] = {-120.0, -156.5};

double Dso5200Control::rawFromDac(unsigned channel, double dac) const {
    return kDacSlope[channel] * dac + kDacIntercept[channel];
}

uint16_t Dso5200Control::dacFromRaw(unsigned channel, double raw) const {
    const double dac = (raw - kDacIntercept[channel]) / kDacSlope[channel];
    return (uint16_t)std::clamp(dac + 0.5, 0.0, 4095.0); // DAC de 12 bits
}

// Cuenta del ADC que corresponde a 0 V: sale directamente del DAC de offset enviado, más la
// corrección opcional medida con `zero` (por canal y grupo).
double Dso5200Control::rawZero(unsigned channel) const {
    return rawFromDac(channel, voltage[channel].offsetDac) + zeroCorrection[channel][hwGroupOf(voltage[channel].gain)];
}

bool Dso5200Control::calibrateZero(unsigned channel, double *correctionOut) {
    if (channel >= kChannels) return false;
    std::lock_guard<std::mutex> lock(ioMutex);
    if (lastRawMean[channel] < 0.0) return false;
    // En GND por software la entrada sigue conectada: su media no es el cero.
    if (voltage[channel].coupling == Coupling::GND) return false;
    const unsigned group = hwGroupOf(voltage[channel].gain);
    zeroCorrection[channel][group] = lastRawMean[channel] - rawFromDac(channel, voltage[channel].offsetDac);
    if (correctionOut) *correctionOut = zeroCorrection[channel][group];
    return true;
}

Dso5200Control::Dso5200Control(USBDevice *device, bool debugLog) : device(device), debugLog(debugLog) {
    retrieveChannelLevelData();

    // Fix for a real bug found testing against hardware: the DSO-5200's ETsrBits.triggerSource
    // field uses an inverted channel mapping (ported from HantekDsoControl::setTriggerSource(),
    // which computes `1 - hardwareID`). Left at its zero-initialized default, the trigger
    // comparator ends up watching CH2 instead of CH1 - it would never see a real edge on the
    // signal connected to CH1, so the tool always fell back to force-triggering (unstable
    // display). trigger.source is fixed to channel 0 (CH1) in this tool, so this only needs
    // setting once, here. CH2 como fuente NO se consigue con este campo (probado 22-nov-2026, ver
    // debugSetRawTriggerSource): con el protocolo conocido el disparo por hardware es solo de CH1.
    triggerCommand.setTriggerSource((uint8_t)(1 - trigger.source));
    bulkCommand(triggerCommand);

    doSetChannelUsed(0, true);
    doSetChannelUsed(1, true);
    // Arranque en DC (22-nov-2026). Antes el bit de acoplamiento quedaba en su valor por omisión
    // (0 = AC) y todo se medía en AC sin saberlo: la CAL (0..2 V) se veía como -1..+1 V. Aquí solo
    // se prepara el bit; lo envía doSetGain() justo después, junto con los relés de grupo.
    relaysCommand.setCoupling(0, voltage[0].coupling != Coupling::AC);
    relaysCommand.setCoupling(1, voltage[1].coupling != Coupling::AC);
    doSetGain(0, kGain[voltage[0].gain].voltsPerDiv);
    doSetGain(1, kGain[voltage[1].gain].voltsPerDiv);
    doSetTriggerSlopeInternal(0);

    bufferCommand.setUsedPre(DTriggerPositionUsed::ON);
    bufferCommand.setUsedPost(DTriggerPositionUsed::ON);
    bufferCommand.setRecordLength(1);
    bulkCommand(bufferCommand);

    doSetRecordTime(targetTimebaseSeconds);

    running = true;
    worker = std::thread(&Dso5200Control::threadMain, this);
}

Dso5200Control::~Dso5200Control() {
    running = false;
    if (worker.joinable()) worker.join();
}

void Dso5200Control::start() { sampling = true; }
void Dso5200Control::stop() { sampling = false; }
bool Dso5200Control::isSampling() const { return sampling.load(); }

void Dso5200Control::setLastError(const std::string &message) {
    std::lock_guard<std::mutex> lock(statusMutex);
    lastError = message;
}

// --- Public setters (called from the CLI thread) ---------------------------

bool Dso5200Control::setTimebase(double secondsPerScreen) {
    if (secondsPerScreen <= 0.0) return false;
    std::lock_guard<std::mutex> lock(ioMutex);
    targetTimebaseSeconds = secondsPerScreen;
    return doSetRecordTime(secondsPerScreen);
}

bool Dso5200Control::setVoltsPerDiv(int channel, double voltsPerDiv) {
    if (channel < 0 || channel >= (int)kChannels || voltsPerDiv <= 0.0) return false;
    std::lock_guard<std::mutex> lock(ioMutex);
    return doSetGain((unsigned)channel, voltsPerDiv);
}

bool Dso5200Control::setChannelEnabled(int channel, bool enabled) {
    if (channel < 0 || channel >= (int)kChannels) return false;
    std::lock_guard<std::mutex> lock(ioMutex);
    return doSetChannelUsed((unsigned)channel, enabled);
}

bool Dso5200Control::setCoupling(int channel, Coupling coupling) {
    if (channel < 0 || channel >= (int)kChannels) return false;
    std::lock_guard<std::mutex> lock(ioMutex);
    return doSetCoupling((unsigned)channel, coupling);
}

bool Dso5200Control::setTriggerSlope(TriggerSlope slope) {
    std::lock_guard<std::mutex> lock(ioMutex);
    return doSetTriggerSlopeInternal(slope == TriggerSlope::Rising ? 0 : 1);
}

bool Dso5200Control::setTriggerLevel(double volts) {
    std::lock_guard<std::mutex> lock(ioMutex);
    return doSetTriggerLevel(trigger.source, volts);
}

std::string Dso5200Control::statusText() const {
    std::ostringstream oss;
    oss.setf(std::ios::fixed);
    oss.precision(3);
    oss << "sampling=" << (sampling.load() ? "on" : "off") << " samplerate=" << (samplerateCurrent / 1e6) << "MS/s"
        << " fastRate=" << (fastRateActive ? "yes" : "no") << " ch1=" << (voltage[0].used ? "on" : "off") << "@"
        << kGain[voltage[0].gain].voltsPerDiv << "V/div"
        << " ch2=" << (voltage[1].used ? "on" : "off") << "@" << kGain[voltage[1].gain].voltsPerDiv << "V/div"
        << " slope=" << (trigger.slope == 0 ? "rising" : "falling")
        << " triggerLevel=" << trigger.level[trigger.source] << "V(ch" << (trigger.source + 1) << ")";
    for (unsigned ch = 0; ch < kChannels; ++ch) {
        if (!voltage[ch].used) continue;
        static const char *const kCouplingName[] = {"DC", "AC", "GND"};
        oss << " ch" << (ch + 1) << "[" << kCouplingName[(int)voltage[ch].coupling]
            << " grupo=" << hwGroupOf(voltage[ch].gain) << " offset=" << voltage[ch].offset
            << " zeroCorr=" << zeroCorrection[ch][hwGroupOf(voltage[ch].gain)] << " recortadas=" << lastClipped[ch]
            << "]";
    }
    std::lock_guard<std::mutex> lock(statusMutex);
    if (!lastError.empty()) oss << " lastError=\"" << lastError << "\"";
    return oss.str();
}

// --- Ported device logic -----------------------------------------------------

bool Dso5200Control::isFastRate() const { return fastRateActive; }

unsigned Dso5200Control::getRecordLength() const { return fastRateActive ? kRecordLengthMulti : kRecordLengthSingle; }

unsigned Dso5200Control::getSampleCount() const {
    return isFastRate() ? getRecordLength() : getRecordLength() * kChannels;
}

double Dso5200Control::getBestSamplerate(double samplerate, bool fastRate, bool maximum,
                                         unsigned *downsamplerOut) const {
    if (samplerate <= 0.0) return 0.0;

    const double base = fastRate ? kMultiBase : kSingleBase;
    const double max = fastRate ? kMultiMax : kSingleMax;

    double bestDownsampler = base / kBufferDivider / samplerate;
    double bestSamplerate;

    if (bestDownsampler < 1.0 && (samplerate <= max / kBufferDivider || !maximum)) {
        bestDownsampler = 0.0;
        bestSamplerate = max / kBufferDivider;
    } else {
        // DSO-5200 may not support all downsampling factors, requires testing (same caveat as upstream).
        bestDownsampler = maximum ? std::ceil(bestDownsampler) : std::floor(bestDownsampler);
        if (bestDownsampler > kMaxDownsampler) bestDownsampler = kMaxDownsampler;
        bestSamplerate = base / bestDownsampler / kBufferDivider;
    }

    if (downsamplerOut) *downsamplerOut = (unsigned)bestDownsampler;
    return bestSamplerate;
}

bool Dso5200Control::updateSamplerate(unsigned downsamplerValue, bool fastRate) {
    const double base = fastRate ? kMultiBase : kSingleBase;
    const double max = fastRate ? kMultiMax : kSingleMax;

    // Split the resulting divider into the values understood by the device.
    const long int valueSlow = std::max(((long int)downsamplerValue - 3) / 2, (long int)0);
    const unsigned char valueFast = (unsigned char)((long int)downsamplerValue - valueSlow * 2);

    samplerateCommand.setSamplerateFast((uint8_t)(4 - valueFast));
    samplerateCommand.setSamplerateSlow(valueSlow == 0 ? 0 : (uint16_t)(0xffff - valueSlow));
    triggerCommand.setFastRate(fastRate);

    bulkCommand(samplerateCommand);
    bulkCommand(triggerCommand);

    fastRateActive = fastRate;
    downsampler = downsamplerValue;
    // MEDIDO 30-nov-2026 con el generador ESP32: con el registro fast=3 (downsampler 0 o 1) el
    // aparato va a su máximo, 250 MS/s en el modo rápido, no a base/1 = 200 MS/s.
    if (downsamplerValue > 1)
        samplerateCurrent = base / kBufferDivider / downsamplerValue;
    else
        samplerateCurrent = max / kBufferDivider;

    if (debugLog) {
        std::cerr << "[dso5200] updateSamplerate(downsampler=" << downsamplerValue << ", fastRate=" << fastRate
                   << "): valueSlow=0x" << std::hex << (valueSlow == 0 ? 0 : (uint16_t)(0xffff - valueSlow))
                   << " valueFast=0x" << (int)(4 - valueFast) << std::dec
                   << " samplerateCurrent=" << samplerateCurrent << "\n";
    }

    doSetPretriggerPosition(trigger.position);
    return true;
}

bool Dso5200Control::applyTimebaseTableEntry(unsigned index, double *windowOut) {
    const TimebaseEntry &entry = kSlowTimebaseTable[index];
    // Muestreo medido de la tabla (ver kSlowTimebaseTable), no calculado: el registro `fast` es un
    // selector, no parte del divisor.
    const double sr = entry.samplerate;

    samplerateCommand.setSamplerateFast(entry.fast);
    samplerateCommand.setSamplerateSlow(entry.slow);
    triggerCommand.setFastRate(false);

    if (debugLog) {
        std::cerr << "[dso5200] applyTimebaseTableEntry(index=" << index << "): slow=0x" << std::hex
                   << entry.slow << " fast=0x" << (int)entry.fast << std::dec << " sr=" << sr << "\n";
    }

    bulkCommand(samplerateCommand);
    bulkCommand(triggerCommand);

    fastRateActive = false;
    downsampler = (unsigned)std::lround(kSingleBase / sr);
    samplerateCurrent = sr;
    if (windowOut) *windowOut = (double)kRecordLengthSingle / sr;

    doSetPretriggerPosition(trigger.position);
    return true;
}

bool Dso5200Control::doSetRecordTime(double duration) {
    if (duration <= 0.0) return false;

    // La ventana más corta que cubra la pantalla pedida (con un 1 % de tolerancia). Antes se
    // elegía la más cercana en escala logarítmica, que podía ser más corta que la pantalla: a
    // 50 µs/div la traza se cortaba (30-nov-2026). Si ninguna alcanza, la más larga.
    unsigned bestIndex = kSlowTimebaseTableSize - 1;
    for (unsigned i = 0; i < kSlowTimebaseTableSize; ++i) {
        const double window = (double)kRecordLengthSingle / kSlowTimebaseTable[i].samplerate;
        if (window >= duration * 0.99) {
            bestIndex = i;
            break;
        }
    }

    // Con un solo canal activo, la entrada más rápida (125 MS/s, 81,92 µs) se sirve en el modo
    // rápido: misma ventana, pero 250 MS/s y 20480 muestras (medido el 30-nov-2026, ver
    // updateSamplerate). El modo rápido con otros divisores no está verificado, así que no se usa.
    if (bestIndex == 0 && usedChannels <= 1) return updateSamplerate(1, true);

    return applyTimebaseTableEntry(bestIndex, nullptr);
}

// Relé de acoplamiento (bit 0x02 de data[3] para CH1, 0x10 de data[6] para CH2). MEDIDO
// 22-nov-2026 con la CAL (cuadrada 0..2 V, 1 kHz) a 0.5 V/div: bit=0 -> -1..+1 V (media 0, AC);
// bit=DC -> 0..+2.03 V (media +1.01 V), en los dos canales, reversible. El cero y las ganancias
// calibrados en AC siguen valiendo en DC (nivel bajo -0.015 V, amplitud 2.03-2.09 Vpp).
// doSetGain() conserva este bit porque setBelow1V()/setBelow100mV() escriben otros bytes.
bool Dso5200Control::doSetCoupling(unsigned channel, Coupling coupling) {
    voltage[channel].coupling = coupling;
    relaysCommand.setCoupling(channel, coupling != Coupling::AC); // GND: relé en DC, 0 V por software
    return device->controlWrite(&relaysCommand) >= 0;
}

bool Dso5200Control::doSetGain(unsigned channel, double gain) {
    // Find the lowest gain step that's at least as high as the requested V/div.
    unsigned gainID;
    for (gainID = 0; gainID < 8; ++gainID)
        if (kGain[gainID].voltsPerDiv >= gain) break;

    gainCommand.setGain(channel, kGain[gainID].index);

    // Real bug found testing against hardware: the audible relay clicks happen entering 100mV, 1V
    // and 10V (between gainID 1-2, 4-5, 7-8), one position earlier than the previous below1V/
    // below100mV thresholds assumed (gainID>=3 boundary, i.e. between 2-3 and 5-6) - so gainID==2
    // (100mV) was getting the *wrong* relay state entirely (same as 20mV/50mV instead of its own
    // group), not just a wrong calibration constant. Direct hardware testing (rawgaintest, see the
    // kGain[]/kVoltageLimit[] comment above) confirmed the corrected grouping and also found
    // below1V/below100mV behave as a 2-bit "how many are set" gain-level selector (0 set = lowest
    // gain, both set = highest), not two independent thresholds - hence the two checks below are
    // both keyed off contiguous ranges ending at the *correct* group boundaries (gainID<=2 and
    // gainID<=5), not the old off-by-one ones.
    // Equivale a los umbrales gainID<=5 / gainID<=2 anteriores, ahora tomados de kHwGroup.
    const HwGroup &group = kHwGroup[hwGroupOf(gainID)];
    relaysCommand.setBelow1V(channel, group.below1V);
    relaysCommand.setBelow100mV(channel, group.below100mV);

    voltage[channel].gain = gainID;

    bulkCommand(gainCommand);
    device->controlWrite(&relaysCommand);

    return doSetOffset(channel, voltage[channel].offset);
}

bool Dso5200Control::debugSetRawGain(unsigned channel, uint8_t gainBits, bool below1V, bool below100mV) {
    std::lock_guard<std::mutex> lock(ioMutex);
    gainCommand.setGain(channel, gainBits);
    relaysCommand.setBelow1V(channel, below1V);
    relaysCommand.setBelow100mV(channel, below100mV);
    bulkCommand(gainCommand);
    int rc = device->controlWrite(&relaysCommand);
    // Re-center the offset DAC after any gain/relay change, same as the real doSetGain() path -
    // otherwise the offset stays at whatever raw value the *previous* combo left it at, which can
    // clip/saturate the new one and make amplitude comparisons meaningless.
    doSetOffset(channel, 0.5);
    return rc >= 0;
}

// `offset` = posición de los 0 V como fracción 0..1 del rango del ADC (0.5 = centro, cuenta 511.5).
// Se traduce a DAC con la ley medida (kDacSlope/kDacIntercept). Ya no se usa la tabla offsetLimit de
// la EEPROM: se comprobó (21-nov-2026) que este código la lee desalineada - la EEPROM guarda 10
// pasos por canal (10 mV..10 V) y aquí se leen 9, así que CH1 usaba la entrada del paso anterior y
// CH2 arrancaba una entrada corrida (su gainID 0 leía el paso de 10 V de CH1).
bool Dso5200Control::doSetOffset(unsigned channel, double offset) {
    offset = std::clamp(offset, 0.0, 1.0);
    const uint16_t dac = dacFromRaw(channel, offset * kAdcMax);

    offsetCommand.setChannel(channel, dac);
    voltage[channel].offsetDac = dac;
    voltage[channel].offset = offset;

    device->controlWrite(&offsetCommand);

    return doSetTriggerLevel(channel, trigger.level[channel]);
}

bool Dso5200Control::doSetTriggerLevel(unsigned channel, double level) {
    trigger.level[channel] = level;

    // El nivel en voltios se pasa a cuentas del ADC (level*cpv sobre rawZero) y de ahí a DAC con la
    // ley del offset del canal, corrigiendo la escala propia del comparador de disparo. MEDIDO
    // 21-nov-2026 (CH1, CAL ±1 V, ambas pendientes): con la ley del offset sin corregir, el umbral
    // real era kTrigGain*(pedido) + kTrigOffsetCounts en cuentas sobre el cero. Ventanas de enganche
    // pedidas: grupo 0.2-1 V [-0.975, +0.625] V y grupo mV (x10) [-0.105, +0.065] V, para una
    // señal de ±111 cuentas en ambos: misma corrección en cuentas en los dos grupos (1.25/24.5 y
    // 1.21/26.1). Igual para subida y bajada (un solo comparador).
    const double wantedCounts = level * countsPerVolt(channel);
    const double levelCounts = rawZero(channel) + (wantedCounts - kTrigOffsetCounts) / kTrigGain;
    const uint16_t levelValue = dacFromRaw(channel, levelCounts);

    if (debugLog) {
        std::cerr << "[dso5200] doSetTriggerLevel(ch=" << channel << ", level=" << level
                  << "V): gain=" << voltage[channel].gain << " offsetDac=" << voltage[channel].offsetDac
                  << " rawZero=" << rawZero(channel) << " levelCounts=" << levelCounts
                  << " -> levelValue=" << levelValue << " (trigger.source=" << trigger.source << ")\n";
    }

    if (channel == trigger.source) {
        offsetCommand.setTrigger(levelValue);
        int rc = device->controlWrite(&offsetCommand);
        if (debugLog) std::cerr << "[dso5200] controlWrite(offsetCommand) -> " << rc << "\n";
    }
    return true;
}

bool Dso5200Control::doSetTriggerSlopeInternal(uint8_t slope) {
    triggerCommand.setTriggerSlope(slope);
    trigger.slope = slope;
    bulkCommand(triggerCommand);
    return true;
}

bool Dso5200Control::doSetChannelUsed(unsigned channel, bool used) {
    voltage[channel].used = used;
    unsigned channelCount = (voltage[0].used ? 1u : 0u) + (voltage[1].used ? 1u : 0u);

    UsedChannels usedChannelsValue = UsedChannels::USED_CH1;
    if (voltage[1].used) usedChannelsValue = voltage[0].used ? UsedChannels::USED_CH1CH2 : UsedChannels::USED_CH2;

    triggerCommand.setUsedChannels((uint8_t)usedChannelsValue);
    bulkCommand(triggerCommand);

    const bool fastRateChanged = (usedChannels <= 1) != (channelCount <= 1);
    usedChannels = channelCount;

    // Fast rate availability changed, which affects the current samplerate mapping.
    if (fastRateChanged) doSetRecordTime(targetTimebaseSeconds);

    return true;
}

bool Dso5200Control::doSetPretriggerPosition(double position) {
    const unsigned recordLength = getRecordLength();

    // Real bug found testing against hardware: this used `position * samplerateCurrent`, treating
    // `position` as if it were already a time offset in seconds - but every caller in this port
    // passes the raw 0..1 screen-fraction (see trigger.position's declaration), never converted to
    // seconds. Upstream OpenHantek's GUI does that conversion itself before calling the equivalent
    // function (main.cpp: `position * horizontal.timebase * DIVS_TIME`), which is dimensionally
    // just `position * recordLength` once you cancel out timebase*DIVS_TIME/samplerate = recordLength
    // - so multiplying by recordLength directly is the correct, simpler equivalent for a 0..1
    // fraction input. With the old formula, the default position=0.0 happened to still produce
    // *a* value (0 either way) - which is why this was never caught - but it made TriggerPositionPre/
    // Post (0xd7ff/0xffff) diverge from what the real DSO-5200A software actually sends for its own
    // default, centered trigger position (0xebff/0xebff, confirmed byte-for-byte via USB capture of
    // the official Windows software - see docs/GUIA_ESTUDIO.md). Symptom: capture buffers reading
    // as one tiny transition edge plus stale/flat filler for the rest of the record.
    // En modo rápido el aparato junta los dos ADC en un canal y guarda 2 muestras por posición de
    // memoria: los contadores de pre/postdisparo cuentan POSICIONES (recordLength / kChannels), no
    // muestras. Antes solo se dividía la posición y no la longitud: el predisparo pedido se salía de
    // rango y el registro quedaba entero DESPUÉS del flanco (MEDIDO 2026-11-25 con la CAL, 2-20 µs/div:
    // 361 de 361 registros sin flanco; dividiendo ambos, el flanco cae en la muestra 10240 de 20480).
    double positionSamples = position * recordLength;
    unsigned counterLength = recordLength;
    if (isFastRate()) {
        positionSamples /= kChannels;
        counterLength /= kChannels;
    }

    const unsigned positionPre = 0xffff - counterLength + (unsigned)positionSamples;
    const unsigned positionPost = 0xffff - (unsigned)positionSamples;

    bufferCommand.setTriggerPositionPre((uint16_t)positionPre);
    bufferCommand.setTriggerPositionPost((uint16_t)positionPost);
    bulkCommand(bufferCommand);

    trigger.position = position;
    return true;
}

bool Dso5200Control::retrieveChannelLevelData() {
    int errorCode = device->controlRead(&getLimitsCommand);
    if (errorCode < 0) {
        setLastError("Couldn't get channel level data from oscilloscope: " + libUsbErrorString(errorCode));
        return false;
    }
    std::memcpy(offsetLimit, getLimitsCommand.data(), sizeof(OffsetsPerGainStep) * kChannels);
    return true;
}

// Note: upstream OpenHantek decodes the raw GETCAPTURESTATE trigger point with a bit-inversion
// trick before using it (see calculateTriggerPoint() history for the exact algorithm; it's also
// used unmodified in the sigrok hantek-dso driver's dso_get_capturestate(), whose comment admits
// "No idea why the device reports the trigger point this way" - the origin of that decode is
// itself uncertain, empirically reverse-engineered against the DSO-2090/2150). Tested against a
// real DSO-5200A: the decode does NOT apply here - using the raw trigger point directly (see
// threadMain() below) locks the trigger position to within 1-2 samples across dozens of captures,
// while running it through that decode scattered it across the whole capture window. Whatever the
// decode compensates for on other models, the DSO-5200(A) doesn't need it.

int Dso5200Control::bulkCommand(const std::vector<uint8_t> &command, int attempts) {
    int errorCode = device->controlWrite(&beginCommand);
    if (errorCode < 0) return errorCode;
    return device->bulkWrite(command.data(), (unsigned)command.size(), attempts);
}

std::pair<int, unsigned> Dso5200Control::getCaptureState() {
    int errorCode = bulkCommand(BulkGetCaptureState(), 1);
    if (errorCode < 0) return {(int)CAPTURE_ERROR, 0};

    BulkResponseGetCaptureState response;
    errorCode = device->bulkRead(&response);
    if (errorCode < 0) return {(int)CAPTURE_ERROR, 0};

    return {(int)response.getCaptureState(), response.getTriggerPoint()};
}

std::vector<unsigned char> Dso5200Control::getSamples(unsigned &previousSampleCount) {
    int errorCode = bulkCommand(BulkGetData(), 1);
    if (errorCode < 0) {
        setLastError("Getting sample data failed: " + libUsbErrorString(errorCode));
        return {};
    }

    unsigned totalSampleCount = getSampleCount();
    if (totalSampleCount < previousSampleCount)
        std::swap(totalSampleCount, previousSampleCount);
    else
        previousSampleCount = totalSampleCount;

    const unsigned dataLength = totalSampleCount * 2; // kSampleSize (10) > 8

    std::vector<unsigned char> data(dataLength);
    int received = device->bulkReadMulti(data.data(), dataLength);
    if (received < 0) {
        setLastError("Getting sample data failed: " + libUsbErrorString(received));
        return {};
    }
    data.resize((size_t)received);
    return data;
}

CaptureFrame Dso5200Control::convertRawDataToSamples(const std::vector<unsigned char> &rawData) {
    CaptureFrame frame;
    frame.frameNumber = ++frameCounter;
    frame.timestampNs =
        (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    frame.samplerate = samplerateCurrent;

    // Estadísticas del ADC crudo para calibración (ver debugSetRawStats).
    unsigned rawMin = ~0u;
    unsigned rawMax = 0;
    unsigned long long rawSum = 0;
    unsigned long rawCount = 0;
    std::vector<unsigned short> rawValues; // para los niveles de meseta (onda cuadrada)

    if (rawData.size() < 2) return frame;
    const size_t totalSampleCount = rawData.size() / 2; // kSampleSize (10) > 8

    const unsigned extraBitsSize = kSampleSize - 8; // 2
    const unsigned short extraBitsMask = (0x00ff << extraBitsSize) & 0xff00;

    std::vector<std::vector<double>> data(kChannels);
    uint32_t clipped[kChannels] = {0, 0};

    if (isFastRate()) {
        unsigned channel = 0;
        for (; channel < kChannels; ++channel)
            if (voltage[channel].used) break;
        if (channel >= kChannels) return frame;

        data[channel].resize(totalSampleCount);

        const double zero = rawZero(channel);
        const double cpvCh = countsPerVolt(channel);
        unsigned long long chSum = 0;

        // Igual que en el modo normal (ver abajo): `trigger.point * 2` es lo más nuevo del búfer
        // circular. MEDIDO 2026-11-25: sin el `+ kChannels` las 2 primeras muestras eran las del final.
        unsigned bufferPosition = trigger.point * 2 + kChannels;
        for (unsigned pos = 0; pos < totalSampleCount; ++pos, ++bufferPosition) {
            if (bufferPosition >= totalSampleCount) bufferPosition %= totalSampleCount;

            const unsigned short low = rawData[bufferPosition];
            const unsigned extraBitsPosition = bufferPosition % kChannels;
            const unsigned shift = 8 - (kChannels - 1 - extraBitsPosition) * extraBitsSize;
            const unsigned short high =
                ((unsigned short)rawData[totalSampleCount + bufferPosition - extraBitsPosition] << shift) &
                extraBitsMask;

            const unsigned short rawValue = (unsigned short)(low + high);
            if (rawStatsEnabled && channel == rawStatsChannel) {
                rawMin = std::min(rawMin, (unsigned)rawValue);
                rawMax = std::max(rawMax, (unsigned)rawValue);
                rawSum += rawValue;
                ++rawCount;
                rawValues.push_back(rawValue);
            }
            chSum += rawValue;
            if (rawValue == 0 || rawValue >= (unsigned short)kAdcMax) ++clipped[channel];
            data[channel][pos] = ((double)rawValue - zero) / cpvCh;
        }
        if (totalSampleCount) lastRawMean[channel] = (double)chSum / (double)totalSampleCount;
    } else {
        for (unsigned channel = 0; channel < kChannels; ++channel) {
            data[channel].resize(totalSampleCount / kChannels);

            const double zero = rawZero(channel);
            const double cpvCh = countsPerVolt(channel);
            unsigned long long chSum = 0;
            const unsigned extraBitsIndex = 8 - channel * 2;

            // `trigger.point * 2` apunta a la muestra MÁS NUEVA del búfer circular (la última que se
            // escribió), no a la más vieja: el registro empieza en la siguiente. Leer desde
            // `trigger.point * 2` ponía la muestra más nueva como muestra 0 (punto suelto a la
            // izquierda cuando el inicio y el final del registro están en niveles distintos).
            // MEDIDO 2026-11-25 con la CAL: en 136 de 136 registros con inicio != final, la muestra 0
            // coincidía con el final del registro, nunca con el inicio.
            unsigned bufferPosition = trigger.point * 2 + kChannels;
            for (unsigned realPosition = 0; realPosition < data[channel].size();
                ++realPosition, bufferPosition += kChannels) {
                if (bufferPosition >= totalSampleCount) bufferPosition %= totalSampleCount;

                const unsigned short low = rawData[bufferPosition + kChannels - 1 - channel];
                const unsigned short high =
                    ((unsigned short)rawData[totalSampleCount + bufferPosition] << extraBitsIndex) & extraBitsMask;

                const unsigned short rawValue = (unsigned short)(low + high);
                if (rawStatsEnabled && channel == rawStatsChannel) {
                    rawMin = std::min(rawMin, (unsigned)rawValue);
                    rawMax = std::max(rawMax, (unsigned)rawValue);
                    rawSum += rawValue;
                    ++rawCount;
                    rawValues.push_back(rawValue);
                }
                chSum += rawValue;
                if (rawValue == 0 || rawValue >= (unsigned short)kAdcMax) ++clipped[channel];
                data[channel][realPosition] = ((double)rawValue - zero) / cpvCh;
            }
            if (!data[channel].empty()) lastRawMean[channel] = (double)chSum / (double)data[channel].size();
        }
    }

    for (unsigned ch = 0; ch < kChannels; ++ch) {
        if (!voltage[ch].used || data[ch].empty()) continue;
        ChannelFrame cf;
        cf.channelId = (uint8_t)ch;
        cf.voltsPerDiv = (float)kGain[voltage[ch].gain].voltsPerDiv;
        if (voltage[ch].coupling == Coupling::GND) {
            // Sin relé de masa en el hardware: el canal se entrega como 0 V.
            std::fill(data[ch].begin(), data[ch].end(), 0.0);
            clipped[ch] = 0;
        }
        cf.clippedSamples = clipped[ch];
        cf.adcMinVolts = (float)((0.0 - rawZero(ch)) / countsPerVolt(ch));
        cf.adcMaxVolts = (float)((kAdcMax - rawZero(ch)) / countsPerVolt(ch));
        lastClipped[ch] = clipped[ch];
        cf.samples.reserve(data[ch].size());
        for (double v : data[ch]) cf.samples.push_back((float)v);
        frame.channels.push_back(std::move(cf));
    }

    if (rawStatsEnabled && rawCount > 0) {
        std::cerr << "[cal] ch" << (rawStatsChannel + 1) << " raw min=" << rawMin << " max=" << rawMax
                  << " mean=" << ((double)rawSum / (double)rawCount) << " pp=" << (rawMax - rawMin)
                  << " n=" << rawCount << "\n";

        // Niveles de meseta: promedio de las muestras por encima y por debajo de la media. Para una
        // onda cuadrada (CAL) dan los dos niveles sin el sobreimpulso de los flancos (sonda mal
        // compensada), que sí infla min/max. Con la entrada a GND alto≈bajo≈media.
        const double mean = (double)rawSum / (double)rawCount;
        double hiSum = 0, loSum = 0;
        unsigned long hiN = 0, loN = 0;
        for (unsigned short v : rawValues) {
            if (v > mean) {
                hiSum += v;
                ++hiN;
            } else {
                loSum += v;
                ++loN;
            }
        }
        const double hi = hiN ? hiSum / hiN : mean;
        const double lo = loN ? loSum / loN : mean;
        const unsigned ch = rawStatsChannel;
        const double cpv = countsPerVolt(ch);
        std::cerr << "[cal] ch" << (ch + 1) << " meseta alto=" << hi << " bajo=" << lo << " amp=" << (hi - lo)
                  << " ciclo=" << (100.0 * hiN / rawCount) << "% | modelo: grupo=" << hwGroupOf(voltage[ch].gain)
                  << " cpv=" << cpv << " rawZero=" << rawZero(ch) << " Vamp=" << ((hi - lo) / cpv)
                  << " Vbajo=" << ((lo - rawZero(ch)) / cpv) << "\n";
    }

    return frame;
}

void Dso5200Control::threadMain() {
    while (running.load()) {
        int sleepMs = 100;

        if (sampling.load()) {
            std::lock_guard<std::mutex> lock(ioMutex);

            const int previousState = captureState;
            unsigned triggerPoint;
            std::tie(captureState, triggerPoint) = getCaptureState();
            trigger.point = triggerPoint; // raw value, no bit-decode (see the comment below retrieveChannelLevelData())

            if (debugLog && captureState == CAPTURE_READY5200) {
                std::cerr << "[dso5200] trigger.point=" << trigger.point << " (bufferPosition starts at "
                          << trigger.point * 2 << ")\n";
            }

            if (debugLog && captureState != previousState) {
                std::cerr << "[dso5200] captureState " << previousState << " -> " << captureState
                          << " (cycleCounter=" << cycleCounter << " startCycle=" << startCycle
                          << " cycleTimeMs=" << cycleTimeMs << ")\n";
            }

            if (captureState == (int)CAPTURE_ERROR) {
                setLastError("Getting capture state failed");
            } else {
                switch (captureState) {
                case CAPTURE_READY5200: {
                    std::vector<unsigned char> rawData = getSamples(expectedSampleCount);
                    if (debugLog)
                        std::cerr << "[dso5200] getSamples() -> " << rawData.size() << " bytes (expected "
                                  << expectedSampleCount << " samples, samplingStarted=" << samplingStarted << ")\n";
                    if (samplingStarted && !rawData.empty()) {
                        CaptureFrame frame = convertRawDataToSamples(rawData);
                        if (debugLog)
                            std::cerr << "[dso5200] frame #" << frame.frameNumber << " with "
                                      << frame.channels.size() << " channel(s)\n";
                        if (onFrame) onFrame(frame);
                    }
                    samplingStarted = false;

                    if (!sampling.load()) break;
                    [[fallthrough]];
                }
                case CAPTURE_WAITING:
                case CAPTURE_SAMPLING:
                    // Deliberate deviation from upstream OpenHantek: the original only runs this
                    // arm/force-trigger/restart logic while captureState == CAPTURE_WAITING, on the
                    // assumption the device keeps cycling back through WAITING if no trigger fires.
                    // Confirmed against real hardware (see docs/GUIA_ESTUDIO.md, Bloque 4/5): with no
                    // signal on the trigger source, the DSO-5200A instead gets stuck in
                    // CAPTURE_SAMPLING indefinitely once armed, and upstream's logic then never gets
                    // another chance to send FORCETRIGGER or to restart the capture - the tool would
                    // hang forever. Sharing this case with CAPTURE_WAITING lets the same
                    // arm/force/restart-on-timeout logic run regardless of which of the two states
                    // polling finds it in.
                    expectedSampleCount = getSampleCount();

                    if (samplingStarted) {
                        ++cycleCounter;

                        if (cycleCounter == startCycle) {
                            bulkCommand(BulkTriggerEnabled());
                        } else if (cycleCounter >= 8 + startCycle) {
                            // No trigger mode is exposed by this tool (always "auto"): force a
                            // trigger periodically so the display keeps updating even without a
                            // matching edge.
                            bulkCommand(BulkForceTrigger());
                        }

                        if (cycleCounter < 20 || cycleCounter < 4000 / cycleTimeMs) break;
                    }

                    // Either never started, or stuck for too long (timeout above) - (re)start.
                    bulkCommand(BulkCaptureStart());
                    samplingStarted = true;
                    cycleCounter = 0;
                    // Same units bug as doSetPretriggerPosition() (see its comment): trigger.position
                    // is a 0..1 screen fraction here, not a time offset in seconds, so it must be
                    // converted to milliseconds-into-the-window before dividing by cycleTimeMs.
                    startCycle =
                        (int)(trigger.position * ((double)getRecordLength() / samplerateCurrent * 1000.0) /
                                  cycleTimeMs +
                              1.0);
                    break;

                default:
                    break;
                }
            }

            cycleTimeMs = std::clamp((int)((double)getRecordLength() / samplerateCurrent * 250), 10, 1000);
            sleepMs = cycleTimeMs;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    }
}
