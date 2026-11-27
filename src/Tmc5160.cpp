// Controla el TMC5160 por SPI y genera los pulsos STEP/DIR del motor mediante temporizador de hardware.
#include "Tmc5160.h"
#include "EventLog.h"
#include "GcodePlanner.h"

#include "Uptime.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_rom_sys.h>
#include <esp_random.h>
#include <driver/timer.h>
#include <esp_timer.h>
#include <soc/gpio_struct.h>
#include <math.h>

namespace
{
// Pines de selección SPI, habilitación activa en bajo y control STEP/DIR.
constexpr uint8_t chipSelectPin = 10;
constexpr uint8_t enablePin = 4;
constexpr uint8_t stepPin = 5;
constexpr uint8_t directionPin = 6;
constexpr uint8_t mosiPin = 11;
constexpr uint8_t misoPin = 12;
constexpr uint8_t clockPin = 13;
constexpr timer_group_t stepTimerGroup = TIMER_GROUP_0;
constexpr timer_idx_t stepTimerIndex = TIMER_0;
constexpr uint16_t stepTimerDivider = 2;
portMUX_TYPE stepTimerLock = portMUX_INITIALIZER_UNLOCKED;
// Direcciones de registros SPI y máscaras de configuración y diagnóstico.
constexpr uint8_t ioinRegister = 0x04;
constexpr uint8_t globalConfigRegister = 0x00;
constexpr uint8_t globalStatusRegister = 0x01;
constexpr uint8_t globalScalerRegister = 0x0B;
constexpr uint8_t currentRegister = 0x10;
constexpr uint8_t powerDownRegister = 0x11;
constexpr uint8_t stepIntervalRegister = 0x12;
constexpr uint8_t pwmThresholdRegister = 0x13;
constexpr uint8_t coolThresholdRegister = 0x14;
constexpr uint8_t microstepCounterRegister = 0x6A;
constexpr uint8_t microstepCurrentRegister = 0x6B;
constexpr uint8_t chopperRegister = 0x6C;
constexpr uint8_t coolConfigRegister = 0x6D;
constexpr uint8_t driverStatusRegister = 0x6F;
constexpr uint8_t pwmConfigRegister = 0x70;
constexpr uint32_t enableQuietMask = 1UL << 2;
constexpr uint32_t diagConfigMask = 0x1ffUL << 5; // Selección de señales y modo eléctrico de DIAG0/1.
constexpr uint32_t quietActiveMask = 1UL << 14;
constexpr uint32_t standstillMask = 1UL << 31;
constexpr uint32_t temperatureWarningMask = 1UL << 26;
constexpr uint32_t overtemperatureMask = 1UL << 25;
constexpr uint32_t stallDetectedMask = 1UL << 24;
constexpr uint32_t shortCircuitMask = (3UL << 27) | (3UL << 12);
constexpr uint32_t driverErrorMask = 1UL << 1;
constexpr uint32_t driverResetMask = 1UL;
constexpr uint32_t undervoltageMask = 1UL << 2;
constexpr uint16_t stallGuardMinRpm = 10;
constexpr uint32_t quietPwmConfig = 0xC40C001E; // Autoescala y autoajuste de StealthChop2.
constexpr unsigned long quietSetupMs = 180;
constexpr uint32_t chopperBase = 0x10410153; // Sin el campo MRES; TOFF=3.
constexpr uint8_t microstepResolutionShift = 24;
constexpr uint8_t expectedVersion = 0x30;
constexpr uint32_t enableInputMask = 1UL << 4;
constexpr uint32_t chopperOffTimeMask = 0x0f;
constexpr uint32_t stepDirModeMask = 1UL << 6;
// Cadencias del diagnóstico, las rampas y el límite de tiempo sin renovación del Jog.
constexpr unsigned long pollInterval = 1000;
constexpr unsigned long phaseWindowMs = 500;
constexpr unsigned long phaseMinSampleIntervalMs = 4;
constexpr unsigned phaseSampleCapacity = phaseWindowMs / phaseMinSampleIntervalMs + 1;

// Cada muestra guarda la magnitud estimada de corriente por bobina y su instante.
// El anillo conserva las muestras recientes para calcular RMS sobre una ventana de 500 ms.
struct PhaseSample
{
    unsigned long time;
    Tmc5160::PhaseCurrents current;
};

PhaseSample phaseSamples[phaseSampleCapacity]{};
unsigned phaseSampleCount = 0;
unsigned nextPhaseSample = 0;
unsigned long lastPhaseSampleMs = 0;
unsigned long phaseSampleIntervalMs = phaseMinSampleIntervalMs;
Tmc5160::PhaseCurrents readPhaseCurrents();
constexpr uint32_t timerFrequency = 80000000 / stepTimerDivider; // Reloj APB.
constexpr uint32_t alarmRearmGuardTicks = timerFrequency / 1000000;
constexpr int64_t commandTimeoutUs = 3000000;
constexpr unsigned long rampInterval = 2;
constexpr uint32_t startupTick = timerFrequency / 1000;
constexpr uint32_t minRampPulseSpeed = 5; // Como máximo 100 ms entre flancos.
// Escala de corriente RMS usada para traducir miliamperios a los registros del driver.
constexpr uint32_t fullScaleRmsMicroamps = 3064129; // 0,325 V / 0,075 ohm / sqrt(2).
constexpr uint32_t fullScalePeakMicroamps = 4333333; // 0.325 V / 0.075 ohm.
constexpr uint32_t currentScale = 256U * 32U;
constexpr uint16_t holdLimitMa = 400;
spi_device_handle_t driverSpi = nullptr;

// Agrupa el escalador global y los niveles de corriente de marcha y mantenimiento.
struct CurrentSettings
{
    uint16_t scaler;
    uint8_t run;
    uint8_t hold;
};

// Convierte el límite en miliamperios a un límite para el producto de las escalas.
uint32_t currentProductLimit(uint16_t milliamps)
{
    return uint64_t(milliamps) * 1000 * currentScale / fullScaleRmsMicroamps;
}

// Calcula los valores de registro que representan las corrientes solicitadas.
CurrentSettings calculateCurrent(uint16_t milliamps)
{
    const uint32_t limit = currentProductLimit(milliamps);
    CurrentSettings best{128, 0, 0};
    uint32_t bestProduct = 0;
    for (uint8_t run = 0; run < 32; ++run)
    {
        const uint32_t scaler = std::min<uint32_t>(256, limit / (run + 1));
        const uint32_t product = scaler * (run + 1);
        if (scaler >= 128 && product > bestProduct)
        {
            best.scaler = static_cast<uint16_t>(scaler);
            best.run = run;
            bestProduct = product;
        }
    }
    best.hold = std::min(uint32_t(best.run), currentProductLimit(holdLimitMa) / best.scaler - 1);
    return best;
}

uint16_t selectedMotorStepsPerRevolution = Tmc5160::defaultMotorStepsPerRevolution;
uint16_t selectedRunCurrentLimitMa = Tmc5160::maxRunCurrentMa;
uint16_t selectedRunCurrentMa = Tmc5160::defaultRunCurrentMa;
CurrentSettings selectedCurrent = calculateCurrent(selectedRunCurrentMa);
bool selectedSilentMode = false;
bool stallGuardEnabled = true;
int8_t selectedStallGuardSensitivity = 0;
bool activeSilentMode = false;
bool quietSetupPending = false;
unsigned long quietSetupStarted = 0;
uint32_t quietHoldConfig = 0;
bool enableOutput(const CurrentSettings& current, bool quiet);

// Estado compartido entre el temporizador de pasos y el bucle principal.
volatile int64_t commandDeadlineUs = 0;
volatile uint32_t activeHalfPeriod = 0;
uint64_t programmedStepAlarm = 0;
volatile uint32_t requestedHalfPeriod = 0;
volatile uint32_t firstStepTicksRemaining = 0;
volatile bool waitingForFirstStep = false;
volatile bool stepActive = false;
volatile uint8_t invertedPins = 0;
volatile bool moving = false;
volatile bool outputCommanded = false;
volatile bool jogTimedOut = false;
volatile int64_t positionUnits = 0;
volatile int32_t positionIncrement = 0;
volatile uint32_t positionPulsesLeft = 0;
volatile bool positioning = false;
bool plannedPositioning = false;
volatile bool positionReached = false;
int64_t positionTargetUnits = 0;
int64_t homePositionUnits = 0;
bool hasPositionTarget = false;
uint32_t targetSpeed = 0;
uint32_t selectedJogSpeed = 0;
bool activeDirection = false;
bool requestedDirection = false;
bool reversing = false;
uint32_t jogRampMs = 0;
uint32_t jogDecelerationMs = Tmc5160::defaultRampMs;
uint32_t rampFromSpeed = 0;
uint32_t rampDurationMs = 0;
unsigned long rampStarted = 0;
unsigned long lastRampUpdate = 0;
bool rampFinished = false;
uint8_t microstepResolution = 4; // MRES=4 corresponde a 16 micropasos.
Tmc5160::Status currentStatus{};
unsigned long lastPoll = 0;
bool firstPoll = true;

void IRAM_ATTR writeEnablePin(bool enabled)
{
    if (enabled == bool(invertedPins & Tmc5160::invertEnable))
    {
        GPIO.out_w1ts = 1UL << enablePin;
    }
    else
    {
        GPIO.out_w1tc = 1UL << enablePin;
    }
}

void IRAM_ATTR writeStepPin(bool active)
{
    if (active != bool(invertedPins & Tmc5160::invertStep))
    {
        GPIO.out_w1ts = 1UL << stepPin;
    }
    else
    {
        GPIO.out_w1tc = 1UL << stepPin;
    }
}

void writeDirectionPin(bool positive)
{
    gpio_set_level(static_cast<gpio_num_t>(directionPin), positive != bool(invertedPins & Tmc5160::invertDirection));
}

// Detiene el temporizador y devuelve STEP a su nivel de reposo.
void IRAM_ATTR stopPulses(bool disableOutput)
{
    if (disableOutput)
    {
        writeEnablePin(false);
        outputCommanded = false;
    }
    timer_group_set_counter_enable_in_isr(stepTimerGroup, stepTimerIndex, TIMER_PAUSE);
    writeStepPin(false);
    stepActive = false;
    moving = false;
    positioning = false;
}

// Supervisa el plazo del Jog y alterna STEP. Aplica el nuevo período al completar un pulso.
void IRAM_ATTR onStepTimer()
{
    if (!moving)
    {
        return;
    }

    if (esp_timer_get_time() >= commandDeadlineUs)
    {
        jogTimedOut = true;
        stopPulses(true);
        return;
    }

    if (waitingForFirstStep)
    {
        if (firstStepTicksRemaining > startupTick)
        {
            firstStepTicksRemaining = firstStepTicksRemaining - startupTick;
            return;
        }
        firstStepTicksRemaining = 0;
        if (requestedHalfPeriod == 0)
        {
            return;
        }

        waitingForFirstStep = false;
        activeHalfPeriod = requestedHalfPeriod;
    }

    if (stepActive)
    {
        writeStepPin(false);
        // Completa el pulso final antes de detener el temporizador.
        if (positioning && positionPulsesLeft == 0)
        {
            positionReached = true;
            stopPulses(false);
            return;
        }
    }
    else
    {
        writeStepPin(true);
        positionUnits = positionUnits + positionIncrement;
        if (positioning)
        {
            positionPulsesLeft = positionPulsesLeft - 1;
        }
    }
    stepActive = !stepActive;
    if (!stepActive && activeHalfPeriod != requestedHalfPeriod)
    {
        activeHalfPeriod = requestedHalfPeriod;
    }
}

void IRAM_ATTR handleStepInterrupt(void*)
{
    portENTER_CRITICAL_ISR(&stepTimerLock);
    timer_group_clr_intr_status_in_isr(stepTimerGroup, stepTimerIndex);
    onStepTimer();
    if (moving)
    {
        // La recarga automática conserva el periodo mientras la ISR llegue a tiempo.
        const uint32_t period = activeHalfPeriod;
        const uint64_t elapsed = timer_group_get_counter_value_in_isr(stepTimerGroup, stepTimerIndex);
        const uint64_t alarm = elapsed + alarmRearmGuardTicks >= period ? elapsed + period : period;
        if (alarm != programmedStepAlarm)
        {
            timer_group_set_alarm_value_in_isr(stepTimerGroup, stepTimerIndex, alarm);
            programmedStepAlarm = alarm;
        }
        timer_group_enable_alarm_in_isr(stepTimerGroup, stepTimerIndex);
    }
    portEXIT_CRITICAL_ISR(&stepTimerLock);
}

// Se llama con el temporizador detenido y la sección crítica tomada.
void startStepTimer()
{
    ESP_ERROR_CHECK(timer_set_counter_value(stepTimerGroup, stepTimerIndex, 0));
    timer_group_clr_intr_status_in_isr(stepTimerGroup, stepTimerIndex);
    programmedStepAlarm = activeHalfPeriod;
    ESP_ERROR_CHECK(timer_set_alarm_value(stepTimerGroup, stepTimerIndex, programmedStepAlarm));
    ESP_ERROR_CHECK(timer_set_alarm(stepTimerGroup, stepTimerIndex, TIMER_ALARM_EN));
    ESP_ERROR_CHECK(timer_start(stepTimerGroup, stepTimerIndex));
}

// Envía una trama SPI de cinco bytes con dirección y dato de 32 bits.
uint32_t transferRegister(uint8_t address, uint32_t data = 0)
{
    spi_transaction_t transaction{};
    transaction.length = 40;
    alignas(4) uint8_t tx[8]{address, uint8_t(data >> 24), uint8_t(data >> 16), uint8_t(data >> 8), uint8_t(data)};
    alignas(4) uint8_t rx[8]{};
    transaction.tx_buffer = tx;
    transaction.rx_buffer = rx;
    if (spi_device_polling_transmit(driverSpi, &transaction) != ESP_OK) return 0;
    esp_rom_delay_us(1);
    return (uint32_t(rx[1]) << 24) | (uint32_t(rx[2]) << 16) | (uint32_t(rx[3]) << 8) | rx[4];
}

// El TMC5160 devuelve el resultado de una lectura en la siguiente trama SPI.
// Se repite la dirección para recuperar el dato solicitado.
uint32_t readRegister(uint8_t address)
{
    transferRegister(address);
    const uint32_t value = transferRegister(address);
    return value;
}

// Activa el bit de escritura de la dirección antes de enviar el valor.
void writeRegister(uint8_t address, uint32_t value)
{
    transferRegister(address | 0x80, value);
}

// El temporizador genera dos flancos por pulso completo. Convierte micropasos por segundo a ticks entre flancos.
uint32_t halfPeriodForSpeed(uint32_t speed)
{
    const uint32_t frequency = 2UL * speed;
    return (timerFrequency + frequency - 1) / frequency;
}

// Obtiene la velocidad de pulso actual a partir del período activo.
uint32_t pulseSpeed()
{
    portENTER_CRITICAL(&stepTimerLock);
    const uint32_t period = activeHalfPeriod;
    const bool pulsing = moving && !waitingForFirstStep;
    portEXIT_CRITICAL(&stepTimerLock);
    return pulsing ? (timerFrequency + period) / (2UL * period) : 0;
}

// Calcula la espera inicial antes del primer paso al acelerar desde reposo.
uint32_t firstStepDelay(uint32_t speed, uint32_t durationMs)
{
    // Desde reposo, el primer impulso llega cuando la rampa ha recorrido un micropaso.
    return static_cast<uint32_t>(ceil(sqrt(2000.0 * durationMs / speed)) * startupTick);
}

// Guarda las velocidades de origen y destino y la duración de la nueva rampa.
void setSpeedRamp(uint32_t from, uint32_t to, uint32_t durationMs)
{
    rampFromSpeed = from;
    targetSpeed = to;
    rampDurationMs = durationMs;
    rampStarted = lastRampUpdate = millis();
    rampFinished = false;
}

// Cambia el sentido cuando ya no hay pulsos y arranca la rampa hacia la velocidad elegida.
bool restartJogFromRest()
{
    const uint32_t firstDelay = firstStepDelay(selectedJogSpeed, jogRampMs);
    portENTER_CRITICAL(&stepTimerLock);
    if (!moving)
    {
        portEXIT_CRITICAL(&stepTimerLock);
        return false;
    }

    timer_group_set_counter_enable_in_isr(stepTimerGroup, stepTimerIndex, TIMER_PAUSE);
    writeStepPin(false);
    stepActive = false;
    writeDirectionPin(requestedDirection);
    activeDirection = requestedDirection;
    positionIncrement = requestedDirection ? abs(positionIncrement) : -abs(positionIncrement);
    waitingForFirstStep = true;
    firstStepTicksRemaining = firstDelay;
    activeHalfPeriod = startupTick;
    requestedHalfPeriod = 0;
    startStepTimer();
    portEXIT_CRITICAL(&stepTimerLock);

    reversing = false;
    setSpeedRamp(0, selectedJogSpeed, jogRampMs);
    return true;
}

// Interpola la velocidad y aplica el final de rampa, incluida la parada o la inversión.
// Actualiza la frecuencia solicitada desde el bucle principal. La interrupción aplica el período en un límite de pulso.
// En posicionamiento se usa la distancia restante para decidir cuándo frenar. En un programa se consulta al planificador.
void updateRamp(unsigned long now)
{
    if (!moving || (rampFinished && !positioning) ||
        now - lastRampUpdate < rampInterval)
    {
        return;
    }
    lastRampUpdate = now;
    const unsigned long elapsed = now - rampStarted;
    rampFinished = elapsed >= rampDurationMs;
    if (rampFinished && targetSpeed == 0)
    {
        if (reversing)
        {
            restartJogFromRest();
            return;
        }
        portENTER_CRITICAL(&stepTimerLock);
        stopPulses(false);
        portEXIT_CRITICAL(&stepTimerLock);
        return;
    }
    uint32_t speed = rampFinished ? targetSpeed
        : (uint64_t(rampFromSpeed) * (rampDurationMs - elapsed) +
           uint64_t(targetSpeed) * elapsed) / rampDurationMs;
    if (positioning)
    {
        // v² = 2ad. Limita la velocidad en función de la distancia pendiente.
        if (plannedPositioning && GcodePlanner::state() == GcodePlanner::State::running)
        {
            speed = GcodePlanner::profileSpeed(Tmc5160::position().units);
        }
        else
        {
            const double brakingSpeed = sqrt(2000.0 * selectedJogSpeed * positionPulsesLeft / jogDecelerationMs);
            speed = std::min(speed, std::max(minRampPulseSpeed, static_cast<uint32_t>(brakingSpeed)));
        }
    }
    if (speed > 0 || (positioning && plannedPositioning))
    {
        requestedHalfPeriod = halfPeriodForSpeed(std::max(minRampPulseSpeed, speed));
    }
}

// Comprueba la identidad del chip y que acepte señales STEP/DIR.
bool validStepDir(uint32_t ioin)
{
    return (ioin >> 24) == expectedVersion && (ioin & stepDirModeMask) != 0;
}

// Combina el valor base de CHOPCONF con el campo de resolución de micropasos.
uint32_t chopperConfig()
{
    return chopperBase | (static_cast<uint32_t>(microstepResolution) << microstepResolutionShift);
}
}

// Configura GPIO, SPI y temporizador con EN deshabilitado. La frecuencia de STEP se controla por hardware durante la marcha.
void Tmc5160::begin()
{
    constexpr auto enable = static_cast<gpio_num_t>(enablePin);
    gpio_config_t enableConfig{};
    enableConfig.pin_bit_mask = 1ULL << enablePin;
    enableConfig.mode = GPIO_MODE_INPUT;
    enableConfig.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&enableConfig));
    ESP_ERROR_CHECK(gpio_set_level(static_cast<gpio_num_t>(stepPin), 0));
    ESP_ERROR_CHECK(gpio_set_level(static_cast<gpio_num_t>(directionPin), 0));
    gpio_config_t motionConfig{};
    motionConfig.pin_bit_mask = (1ULL << stepPin) | (1ULL << directionPin);
    motionConfig.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&motionConfig));
    spi_bus_config_t bus{};
    bus.mosi_io_num = mosiPin;
    bus.miso_io_num = misoPin;
    bus.sclk_io_num = clockPin;
    bus.quadwp_io_num = bus.quadhd_io_num = -1;
    bus.data4_io_num = bus.data5_io_num = bus.data6_io_num = bus.data7_io_num = -1;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t device{};
    device.mode = 3;
    device.clock_speed_hz = 500000;
    device.spics_io_num = chipSelectPin;
    device.queue_size = 1;
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &device, &driverSpi));
    if (validStepDir(readRegister(ioinRegister)))
    {
        writeRegister(chopperRegister, chopperConfig() & ~chopperOffTimeMask);
        const uint32_t config = readRegister(globalConfigRegister);
        if (config != UINT32_MAX)
            writeRegister(globalConfigRegister, config & ~diagConfigMask);
        writeRegister(coolThresholdRegister, 0);
    }
    ESP_ERROR_CHECK(gpio_set_level(enable, 1));
    ESP_ERROR_CHECK(gpio_set_direction(enable, GPIO_MODE_OUTPUT));
    timer_config_t timerConfig{};
    timerConfig.divider = stepTimerDivider;
    timerConfig.counter_dir = TIMER_COUNT_UP;
    timerConfig.counter_en = TIMER_PAUSE;
    timerConfig.alarm_en = TIMER_ALARM_DIS;
    timerConfig.auto_reload = TIMER_AUTORELOAD_EN;
    ESP_ERROR_CHECK(timer_init(stepTimerGroup, stepTimerIndex, &timerConfig));
    ESP_ERROR_CHECK(timer_isr_register(stepTimerGroup, stepTimerIndex, handleStepInterrupt,
                                       nullptr, ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL2, nullptr));
    ESP_ERROR_CHECK(timer_enable_intr(stepTimerGroup, stepTimerIndex));
}

// Atiende la rampa, completa el ajuste silencioso y comprueba periódicamente el enlace SPI y los diagnósticos.
// Recoge las señales de la interrupción y mantiene rampas, muestras de corriente y diagnóstico SPI.
// El registro de eventos se actualiza desde el bucle principal.
void Tmc5160::update()
{
    portENTER_CRITICAL(&stepTimerLock);
    const bool timedOut = jogTimedOut;
    jogTimedOut = false;
    const bool reached = positionReached;
    positionReached = false;
    portEXIT_CRITICAL(&stepTimerLock);
    if (timedOut)
    {
        EventLog::add("Driver OFF: movimiento sin renovación (keepalive) durante 3 s.");
    }
    if (reached)
    {
        EventLog::add("Posición objetivo alcanzada.");
    }
    const unsigned long now = millis();
    if (quietSetupPending && outputCommanded && now - quietSetupStarted >= quietSetupMs)
    {
        writeRegister(currentRegister, quietHoldConfig);
        quietSetupPending = false;
    }
    updateRamp(now);
    if (!outputCommanded)
    {
        phaseSampleCount = 0;
    }
    else if (now - lastPhaseSampleMs >= phaseSampleIntervalMs)
    {
        lastPhaseSampleMs = now;
        // Varía el intervalo para evitar muestrear siempre el mismo punto del ciclo del motor.
        phaseSampleIntervalMs = phaseMinSampleIntervalMs + esp_random() % 3;
        const PhaseCurrents sample = readPhaseCurrents();
        if (sample.aMa < 0 || sample.bMa < 0)
        {
            phaseSampleCount = 0;
        }
        else
        {
            phaseSamples[nextPhaseSample] = {now, sample};
            nextPhaseSample = (nextPhaseSample + 1) % phaseSampleCapacity;
            phaseSampleCount = std::min(phaseSampleCount + 1, phaseSampleCapacity);
        }
    }
    if (!firstPoll && now - lastPoll < pollInterval)
    {
        return;
    }
    lastPoll = now;

    // IOIN identifica el modelo y permite contrastar el estado eléctrico de EN y el modo STEP/DIR.
    const uint32_t ioin = readRegister(ioinRegister);

    const bool responding = (ioin >> 24) == expectedVersion;
    const bool outputDisabled = responding && (ioin & enableInputMask) != 0;
    const uint32_t driverStatus = responding ? readRegister(driverStatusRegister) : UINT32_MAX;
    const uint32_t globalStatus = responding ? readRegister(globalStatusRegister) : UINT32_MAX;
    const bool hasDiagnostics = driverStatus != UINT32_MAX && globalStatus <= 7;
    // TSTEP mide los pulsos en la entrada del driver en unidades de 1/256 de paso completo.
    const uint32_t stepIntervalTicks = responding ? readRegister(stepIntervalRegister) : 0;
    const uint32_t sampledPulseSpeed = pulseSpeed();
    const bool silentActive = hasDiagnostics && (driverStatus & quietActiveMask) != 0;
    // StallGuard requiere movimiento suficiente, salida activa y un modo de regulación compatible.
    const bool stallGuardAvailable = stallGuardEnabled && hasDiagnostics && outputCommanded && !outputDisabled &&
        (driverStatus & (quietActiveMask | standstillMask)) == 0 &&
        sampledPulseSpeed * 60 >= uint32_t(stallGuardMinRpm) * motorStepsPerRevolution() * microsteps();
    const int16_t stallGuardResult = stallGuardAvailable
        ? static_cast<int16_t>(driverStatus & 0x3FFU) : -1;

    const Status nextStatus{
        responding, outputDisabled, responding && (ioin & stepDirModeMask) != 0,
        silentActive, hasDiagnostics, hasDiagnostics && (driverStatus & overtemperatureMask) != 0,
        hasDiagnostics && (driverStatus & temperatureWarningMask) != 0,
        hasDiagnostics && (globalStatus & undervoltageMask) != 0,
        hasDiagnostics && (globalStatus & driverErrorMask) != 0,
        hasDiagnostics && (driverStatus & shortCircuitMask) != 0,
        stallGuardResult, stallGuardEnabled, stepIntervalTicks, sampledPulseSpeed,
        hasDiagnostics && (globalStatus & driverResetMask) != 0,
        stallGuardAvailable && (driverStatus & stallDetectedMask) != 0
    };
    if (nextStatus.driverReset)
    {
        if (!currentStatus.driverReset) EventLog::add("El TMC5160 indicó un reinicio por SPI.");
        writeRegister(globalStatusRegister, driverResetMask);
    }
    if (!nextStatus.responding || !nextStatus.stepDirMode ||
        (outputCommanded && nextStatus.outputDisabled))
    {
        const char* reason = !nextStatus.responding ? "el TMC5160 dejó de responder por SPI"
                           : !nextStatus.stepDirMode ? "el TMC5160 salió del modo STEP/DIR"
                                                     : "EN apareció alto con la salida habilitada";
        char message[96];
        snprintf(message, sizeof(message), "%s (IOIN=0x%08lX)", reason, static_cast<unsigned long>(ioin));
        disable(message);
    }
    if (hasDiagnostics &&
        (nextStatus.overtemperature != currentStatus.overtemperature ||
         nextStatus.temperatureWarning != currentStatus.temperatureWarning ||
         nextStatus.undervoltage != currentStatus.undervoltage ||
         nextStatus.driverError != currentStatus.driverError ||
         nextStatus.shortCircuit != currentStatus.shortCircuit))
    {
        EventLog::add("Diagnóstico: temperatura=%s, UV=%u, error=%u, cortocircuito=%u.",
                      nextStatus.overtemperature ? "alta" : nextStatus.temperatureWarning ? "preaviso" : "normal",
                      unsigned(nextStatus.undervoltage), unsigned(nextStatus.driverError),
                      unsigned(nextStatus.shortCircuit));
    }
    if (firstPoll || nextStatus.responding != currentStatus.responding ||
        nextStatus.outputDisabled != currentStatus.outputDisabled)
    {
        EventLog::add("TMC5160 SPI: %s (IOIN=0x%08lX).",
                      nextStatus.responding ? "identificado" : "sin identificar",
                      static_cast<unsigned long>(ioin));
        printf("TMC5160 SPI: %s | IOIN=0x%08lX\n",
                      nextStatus.responding ? "identificado" : "sin identificacion",
                      static_cast<unsigned long>(ioin));
    }
    currentStatus = nextStatus;
    firstPoll = false;
}

// Devuelve la última lectura de diagnóstico.
Tmc5160::Status Tmc5160::status()
{
    return currentStatus;
}

void Tmc5160::setStallGuardEnabled(bool enabled)
{
    stallGuardEnabled = enabled;
    currentStatus.stallGuardEnabled = enabled;
    currentStatus.stallGuardResult = -1;
    currentStatus.stallDetected = false;
}

int8_t Tmc5160::stallGuardSensitivity()
{
    return selectedStallGuardSensitivity;
}

bool Tmc5160::selectStallGuardSensitivity(long sensitivity)
{
    if (isEnabled() || isMoving() || sensitivity < -64 || sensitivity > 63) return false;
    selectedStallGuardSensitivity = static_cast<int8_t>(sensitivity);
    currentStatus.stallGuardResult = -1;
    return true;
}

namespace
{
// Prepara dirección, incremento de posición y objetivo antes de arrancar el temporizador.
// La sección crítica protege los datos compartidos con la interrupción.
bool startMotion(bool positive, uint32_t speed, uint32_t rampMs, uint32_t decelerationMs,
                 uint32_t positionPulses = 0, bool planned = false)
{
    if (moving || (!planned && GcodePlanner::state() == GcodePlanner::State::running) ||
        !outputCommanded || quietSetupPending || speed < Tmc5160::minJogSpeed ||
        speed > Tmc5160::maxJogSpeed() || rampMs < Tmc5160::minRampMs || rampMs > Tmc5160::maxRampMs ||
        decelerationMs < Tmc5160::minRampMs || decelerationMs > Tmc5160::maxRampMs)
    {
        return false;
    }

    const uint32_t ioin = readRegister(ioinRegister);
    if (!validStepDir(ioin) || (ioin & enableInputMask) != 0 ||
        readRegister(chopperRegister) != chopperConfig() ||
        ((readRegister(globalConfigRegister) & enableQuietMask) != 0) != activeSilentMode)
    {
        Tmc5160::disable("falló la comprobación de registros al iniciar el movimiento");
        return false;
    }

    writeDirectionPin(positive);
    activeDirection = requestedDirection = positive;
    reversing = false;
    selectedJogSpeed = speed;
    jogRampMs = rampMs;
    jogDecelerationMs = decelerationMs;
    const int32_t increment = Tmc5160::positionUnitsPerStep / Tmc5160::microsteps();
    setSpeedRamp(0, speed, rampMs);
    const uint32_t firstDelay = firstStepDelay(speed, rampMs);
    portENTER_CRITICAL(&stepTimerLock);
    positionIncrement = positive ? increment : -increment;
    positionPulsesLeft = positionPulses;
    positioning = positionPulses != 0;
    plannedPositioning = planned;
    commandDeadlineUs = esp_timer_get_time() + commandTimeoutUs;
    waitingForFirstStep = true;
    firstStepTicksRemaining = firstDelay;
    activeHalfPeriod = startupTick;
    requestedHalfPeriod = 0;
    moving = true;
    startStepTimer();
    portEXIT_CRITICAL(&stepTimerLock);
    return true;
}
}

namespace
{
// Programa corriente, micropasos y modo mientras la salida está deshabilitada.
// Verifica los registros antes de activar EN y vuelve a leer IOIN para confirmar la habilitación.
bool enableOutput(const CurrentSettings& current, bool quiet)
{
    const uint32_t ioin = readRegister(ioinRegister);
    if (!validStepDir(ioin))
    {
        Tmc5160::disable("TMC5160 sin respuesta SPI o fuera de modo STEP/DIR al habilitar");
        return false;
    }
    if (outputCommanded)
    {
        if ((ioin & enableInputMask) == 0)
        {
            return true;
        }
        Tmc5160::disable("EN alto durante la comprobación de habilitación");
        return false;
    }
    if ((ioin & enableInputMask) == 0)
    {
        return false;
    }

    const uint32_t globalConfig = readRegister(globalConfigRegister);
    if (globalConfig == UINT32_MAX)
    {
        return false;
    }
    const uint32_t nextGlobalConfig = (globalConfig & ~(enableQuietMask | diagConfigMask)) |
        (quiet ? enableQuietMask : 0);
    const uint32_t runConfig = (6UL << 16) | (uint32_t(current.run) << 8);

    transferRegister(globalScalerRegister | 0x80, current.scaler == 256 ? 0 : current.scaler);
    transferRegister(currentRegister | 0x80, runConfig | (quiet ? current.run : current.hold));
    transferRegister(chopperRegister | 0x80, chopperConfig());
    // SGT es un campo de 7 bits con signo. SEMIN queda a cero y mantiene CoolStep inactivo.
    writeRegister(coolConfigRegister, (static_cast<uint32_t>(selectedStallGuardSensitivity) & 0x7fU) << 16);
    writeRegister(coolThresholdRegister, 0);
    if (quiet)
    {
        transferRegister(powerDownRegister | 0x80, 10);
        // TPWMTHRS = 0 mantiene StealthChop en todo el rango de velocidad.
        transferRegister(pwmThresholdRegister | 0x80, 0);
        transferRegister(pwmConfigRegister | 0x80, quietPwmConfig);
    }
    transferRegister(globalConfigRegister | 0x80, nextGlobalConfig);

    if (readRegister(chopperRegister) != chopperConfig() ||
        readRegister(globalConfigRegister) != nextGlobalConfig ||
        readRegister(microstepCounterRegister) > 1023)
    {
        return false;
    }

    writeEnablePin(true);
    const uint32_t enabledIoin = readRegister(ioinRegister);
    if (!validStepDir(enabledIoin) || (enabledIoin & enableInputMask) != 0)
    {
        Tmc5160::disable("falló la lectura de confirmación al habilitar");
        return false;
    }
    activeSilentMode = quiet;
    quietSetupPending = quiet;
    quietSetupStarted = millis();
    quietHoldConfig = runConfig | current.hold;
    outputCommanded = true;
    currentStatus.outputDisabled = false;
    return true;
}
}

// Aplica la configuración seleccionada y habilita la salida si el driver está preparado.
bool Tmc5160::enable()
{
    return enableOutput(selectedCurrent, selectedSilentMode);
}

// Inicia el movimiento manual y guarda la velocidad y los tiempos de rampa para ajustes posteriores.
bool Tmc5160::startJog(bool positive, uint32_t speed, uint32_t rampMs, uint32_t decelerationMs)
{
    return startMotion(positive, speed, rampMs, decelerationMs);
}

// Toma una instantánea coherente de la posición y el objetivo, que pueden cambiar en la interrupción.
Tmc5160::Position Tmc5160::position()
{
    portENTER_CRITICAL(&stepTimerLock);
    const Position result{positionUnits, positionTargetUnits, homePositionUnits, hasPositionTarget, positioning};
    portEXIT_CRITICAL(&stepTimerLock);
    return result;
}

int32_t Tmc5160::signedPulseSpeed()
{
    const auto speed = static_cast<int32_t>(pulseSpeed());
    return activeDirection ? speed : -speed;
}

namespace
{
// Calcula el sentido y el número de pulsos para llegar a un destino expresado en unidades de 1/256 de paso.
bool moveToUnits(int64_t goal, uint32_t speed, uint32_t rampMs, uint32_t decelerationMs, bool planned = false)
{
    if (moving || (!planned && GcodePlanner::state() == GcodePlanner::State::running) ||
        !outputCommanded || quietSetupPending)
    {
        return false;
    }
    const int64_t delta = goal - Tmc5160::position().units;
    const int64_t increment = Tmc5160::positionUnitsPerStep / Tmc5160::microsteps();
    const uint64_t pulses = (delta < 0 ? -delta : delta) / increment;
    if (pulses > UINT32_MAX || delta % increment != 0 ||
        (pulses != 0 && !startMotion(delta > 0, speed, rampMs, decelerationMs, static_cast<uint32_t>(pulses), planned)))
    {
        return false;
    }
    positionTargetUnits = goal;
    hasPositionTarget = true;
    return true;
}
}

bool Tmc5160::moveToPosition(int32_t steps, uint32_t speed, uint32_t rampMs, uint32_t decelerationMs)
{
    return steps >= -maxPositionSteps && steps <= maxPositionSteps &&
           moveToUnits(int64_t(steps) * positionUnitsPerStep, speed, rampMs, decelerationMs);
}

// Convierte el destino en micropasos a unidades internas y lo ajusta a la cuadrícula alcanzable desde la posición actual.
bool Tmc5160::moveToPulsePosition(int32_t pulses, uint32_t speed, uint32_t rampMs, uint32_t decelerationMs)
{
    const int64_t increment = positionUnitsPerStep / microsteps();
    const int64_t requested = int64_t(pulses) * increment;
    constexpr int64_t limit = int64_t(maxPositionSteps) * positionUnitsPerStep;
    if (requested < -limit || requested > limit) return false;
    const int64_t origin = position().units;
    const int64_t delta = requested - origin;
    const int64_t roundedDelta = (delta + (delta < 0 ? -increment / 2 : increment / 2)) / increment;
    const int64_t target = origin + roundedDelta * increment;
    return target >= -limit && target <= limit && moveToUnits(target, speed, rampMs, decelerationMs);
}

bool Tmc5160::movePlanned(int32_t units, uint32_t speed, uint32_t rampMs, uint32_t decelerationMs)
{
    constexpr int32_t limit = maxPositionSteps * positionUnitsPerStep;
    return units >= -limit && units <= limit && moveToUnits(units, speed, rampMs, decelerationMs, true);
}

bool Tmc5160::moveHome(uint32_t speed, uint32_t rampMs, uint32_t decelerationMs)
{
    return moveToUnits(homePositionUnits, speed, rampMs, decelerationMs);
}

// Guarda la posición estimada actual como referencia de origen mientras el eje está parado.
bool Tmc5160::setHomePosition()
{
    if (moving)
    {
        return false;
    }
    homePositionUnits = position().units;
    return true;
}

namespace
{
// Recalcula la rampa desde la velocidad efectiva hacia el nuevo objetivo.
bool retargetJogSpeed(uint32_t speed)
{
    const uint32_t delayFromRest = waitingForFirstStep ? firstStepDelay(speed, jogRampMs) : 0;
    portENTER_CRITICAL(&stepTimerLock);
    if (!moving)
    {
        portEXIT_CRITICAL(&stepTimerLock);
        return false;
    }
    const uint32_t period = activeHalfPeriod;
    const bool pulsing = !waitingForFirstStep;
    if (pulsing)
    {
        requestedHalfPeriod = period;
    }
    else
    {
        requestedHalfPeriod = 0;
        firstStepTicksRemaining = delayFromRest;
    }
    portEXIT_CRITICAL(&stepTimerLock);

    const uint32_t current = pulsing ? (timerFrequency + period) / (2UL * period) : 0;
    setSpeedRamp(current, speed, speed < current ? jogDecelerationMs : jogRampMs);
    return true;
}
}

// Valida la nueva velocidad y la guarda incluso si hay una inversión en curso.
bool Tmc5160::changeJogSpeed(uint32_t speed)
{
    if (!moving || positioning || isStopping() || speed < minJogSpeed || speed > maxJogSpeed())
    {
        return false;
    }
    if (speed == selectedJogSpeed)
    {
        return true;
    }

    selectedJogSpeed = speed;
    return reversing || retargetJogSpeed(speed);
}

// Decelera antes de invertir el sentido y permite volver al sentido activo durante la maniobra.
bool Tmc5160::changeJogDirection(bool positive)
{
    if (!moving || positioning || isStopping())
    {
        return false;
    }
    if (positive == requestedDirection)
    {
        return true;
    }

    requestedDirection = positive;
    if (positive == activeDirection)
    {
        reversing = false;
        return retargetJogSpeed(selectedJogSpeed);
    }

    const uint32_t speed = pulseSpeed();
    if (speed == 0)
    {
        return restartJogFromRest();
    }

    portENTER_CRITICAL(&stepTimerLock);
    requestedHalfPeriod = activeHalfPeriod;
    portEXIT_CRITICAL(&stepTimerLock);
    reversing = true;
    setSpeedRamp(speed, 0, jogDecelerationMs);
    return true;
}

// Extiende el plazo que vigila la interrupción STEP dentro de una sección crítica.
bool Tmc5160::renewJog()
{
    portENTER_CRITICAL(&stepTimerLock);
    const bool renewed = moving;
    if (renewed)
    {
        commandDeadlineUs = esp_timer_get_time() + commandTimeoutUs;
    }
    portEXIT_CRITICAL(&stepTimerLock);
    return renewed;
}

// Consultas de estado que alimentan el panel y la lógica de control.
bool Tmc5160::isMoving()
{
    return moving;
}

bool Tmc5160::isDecelerating()
{
    if (moving && plannedPositioning && GcodePlanner::state() == GcodePlanner::State::running)
    {
        return !waitingForFirstStep && requestedHalfPeriod > activeHalfPeriod;
    }
    return moving && !rampFinished && targetSpeed < rampFromSpeed;
}

bool Tmc5160::isStopping()
{
    return moving && targetSpeed == 0 && !reversing;
}

bool Tmc5160::isReversing()
{
    return moving && reversing;
}

bool Tmc5160::isEnabled()
{
    return outputCommanded;
}


// Resolución seleccionada y conversiones entre RPM, micropasos y límites de aceleración.
uint16_t Tmc5160::microsteps()
{
    return 256U >> microstepResolution;
}

uint16_t Tmc5160::maxJogRpm()
{
    const uint32_t referenceRpm = microsteps() <= 16 ? 550 : 100;
    return std::min<uint32_t>(referenceRpm * defaultMotorStepsPerRevolution / motorStepsPerRevolution(), UINT16_MAX);
}

uint32_t Tmc5160::maxJogSpeed()
{
    const uint32_t referenceRpm = microsteps() <= 16 ? 550 : 100;
    return referenceRpm * defaultMotorStepsPerRevolution * microsteps() / 60;
}

uint32_t Tmc5160::accelerationMilliPulses(uint16_t rpmPerSecond)
{
    const uint64_t acceleration = uint64_t(rpmPerSecond) * motorStepsPerRevolution() *
                                  microsteps() * 1000 / 60;
    return std::min<uint64_t>(acceleration, UINT32_MAX);
}

uint32_t Tmc5160::minJogAcceleration()
{
    return std::min((accelerationMilliPulses(1) + 999) / 1000, maxJogAcceleration());
}

uint32_t Tmc5160::maxJogAcceleration()
{
    return maxJogSpeed();
}

// Selecciona la resolución del próximo movimiento con el driver deshabilitado.
// La posición se conserva en la unidad interna fija.
bool Tmc5160::selectMicrosteps(uint16_t count)
{
    if (outputCommanded || moving || count == 0 || count > 256 ||
        (count & (count - 1)) != 0)
    {
        return false;
    }

    uint8_t resolution = 0;
    for (uint16_t steps = 256; steps > count; steps >>= 1)
    {
        ++resolution;
    }
    if (resolution != microstepResolution)
    {
        positionUnits = 0;
        homePositionUnits = 0;
        hasPositionTarget = false;
        microstepResolution = resolution;
    }
    return true;
}

uint8_t Tmc5160::pinInversions()
{
    return invertedPins;
}

bool Tmc5160::selectPinInversions(uint8_t mask)
{
    if (outputCommanded || moving || (mask & ~allPinInversions) != 0)
    {
        return false;
    }

    const uint8_t previous = invertedPins;
    const uint8_t changed = previous ^ mask;
    if (changed & invertEnable)
    {
        if (!validStepDir(readRegister(ioinRegister)))
        {
            return false;
        }
        // Antes de probar el nivel inactivo de EN, apaga las etapas de potencia por SPI.
        const uint32_t disabledChopper = chopperConfig() & ~chopperOffTimeMask;
        writeRegister(chopperRegister, disabledChopper);
        if (readRegister(chopperRegister) != disabledChopper)
        {
            return false;
        }
        invertedPins = mask;
        writeEnablePin(false);
        const uint32_t ioin = readRegister(ioinRegister);
        if (!validStepDir(ioin) || (ioin & enableInputMask) == 0)
        {
            invertedPins = previous;
            writeEnablePin(false);
            return false;
        }
    }
    invertedPins = mask;
    writeStepPin(false);
    writeDirectionPin(activeDirection);
    if (changed & (invertDirection | invertStep))
    {
        positionUnits = 0;
        homePositionUnits = 0;
        hasPositionTarget = false;
    }
    return true;
}

namespace
{
// Estima las magnitudes instantáneas a partir de CS_ACTUAL, GLOBALSCALER y las consignas del micropaso.
// Si MSCURACT no aporta una consigna utilizable, calcula el valor con MSCNT y la tabla sinusoidal.
Tmc5160::PhaseCurrents readPhaseCurrents()
{
    const uint32_t ioin = readRegister(ioinRegister);
    if ((ioin >> 24) != expectedVersion) return {-1, -1};
    if (!outputCommanded || (ioin & enableInputMask) != 0) return {0, 0};

    const uint32_t driverStatus = readRegister(driverStatusRegister);
    if (driverStatus == UINT32_MAX ||
        (driverStatus & (overtemperatureMask | shortCircuitMask)) != 0)
    {
        return {-1, -1};
    }

    // GSTAT puede conservar avisos anteriores. La estimación usa el estado actual.
    constexpr uint32_t sineAmplitude = 248;
    constexpr uint64_t divisor = uint64_t(currentScale) * sineAmplitude * 1000;
    const uint32_t currentScaleCode = (driverStatus >> 16) & 0x1F; // CS_ACTUAL.
    const uint64_t scaledPeak = uint64_t(fullScalePeakMicroamps) * selectedCurrent.scaler *
                                (currentScaleCode + 1);
    const auto phaseMilliamps = [scaledPeak](uint32_t magnitude) {
        return static_cast<int16_t>((scaledPeak * magnitude + divisor / 2) / divisor);
    };

    const uint32_t phases = readRegister(microstepCurrentRegister);
    // MSCURACT contiene CUR_A en los bits 24:16 y CUR_B en los bits 8:0.
    const uint32_t rawA = (phases >> 16) & 0x1FF;
    const uint32_t rawB = phases & 0x1FF;
    if (phases != UINT32_MAX && (rawA != 0 || rawB != 0))
    {
        const uint32_t magnitudeA = rawA >= 256 ? 512 - rawA : rawA;
        const uint32_t magnitudeB = rawB >= 256 ? 512 - rawB : rawB;
        return {phaseMilliamps(magnitudeA), phaseMilliamps(magnitudeB)};
    }

    // Con la tabla sinusoidal de serie, MSCNT permite reconstruir ambas consignas.
    const uint32_t counter = readRegister(microstepCounterRegister);
    if (counter > 1023) return {-1, -1};
    constexpr float radiansPerMicrostep = 6.28318530718f / 1024.0f;
    const float angle = counter * radiansPerMicrostep;
    return {phaseMilliamps(lroundf(sineAmplitude * fabsf(cosf(angle)))),
            phaseMilliamps(lroundf(sineAmplitude * fabsf(sinf(angle))))};
}

}

// Calcula la raíz de la media de los cuadrados de las muestras válidas recientes para cada bobina.
Tmc5160::PhaseCurrents Tmc5160::phaseRmsCurrents()
{
    if (!outputCommanded)
        return currentStatus.responding ? PhaseCurrents{0, 0} : PhaseCurrents{-1, -1};

    const unsigned long now = millis();
    uint64_t sumA = 0;
    uint64_t sumB = 0;
    unsigned count = 0;
    for (; count < phaseSampleCount; ++count)
    {
        const unsigned index = (nextPhaseSample + phaseSampleCapacity - 1 - count) % phaseSampleCapacity;
        const auto& sample = phaseSamples[index];
        if (now - sample.time >= phaseWindowMs) break;
        sumA += int32_t(sample.current.aMa) * sample.current.aMa;
        sumB += int32_t(sample.current.bMa) * sample.current.bMa;
    }
    if (count == 0) return {-1, -1};

    return {static_cast<int16_t>(lround(sqrt(double(sumA) / count))),
            static_cast<int16_t>(lround(sqrt(double(sumB) / count)))};
}

// Valores de corriente RMS que se muestran en el panel.
uint16_t Tmc5160::runCurrentMa()
{
    return selectedRunCurrentMa;
}

uint16_t Tmc5160::holdCurrentMa()
{
    const uint32_t product = uint32_t(selectedCurrent.scaler) * (selectedCurrent.hold + 1);
    return (uint64_t(product) * fullScaleRmsMicroamps + 500 * currentScale) /
           (1000 * currentScale);
}

uint16_t Tmc5160::motorStepsPerRevolution()
{
    return selectedMotorStepsPerRevolution;
}

uint16_t Tmc5160::runCurrentLimitMa()
{
    return selectedRunCurrentLimitMa;
}

bool Tmc5160::selectMotorProfile(uint16_t stepsPerRevolution, uint16_t limitMa)
{
    if (stepsPerRevolution == 0 || limitMa < minRunCurrentMa || limitMa > maxRunCurrentMa ||
        limitMa % 10 != 0 || outputCommanded || moving)
    {
        return false;
    }

    if (selectedRunCurrentMa > limitMa && !selectRunCurrent(limitMa)) return false;
    selectedMotorStepsPerRevolution = stepsPerRevolution;
    selectedRunCurrentLimitMa = limitMa;
    return true;
}

// Valida y guarda el ajuste de corriente de marcha.
bool Tmc5160::selectRunCurrent(uint16_t milliamps)
{
    if (outputCommanded || moving || milliamps < minRunCurrentMa ||
        milliamps > runCurrentLimitMa() || milliamps % 10 != 0)
    {
        return false;
    }
    selectedRunCurrentMa = milliamps;
    selectedCurrent = calculateCurrent(milliamps);
    return true;
}

// Consultas del modo solicitado y del progreso del ajuste de StealthChop.
bool Tmc5160::silentMode()
{
    return selectedSilentMode;
}

bool Tmc5160::silentInitializing()
{
    return outputCommanded && quietSetupPending;
}

// Selecciona el modo de regulación con la salida deshabilitada.
bool Tmc5160::selectSilentMode(bool enabled)
{
    if (outputCommanded || moving)
    {
        return false;
    }
    selectedSilentMode = enabled;
    return true;
}

// Cancela el programa y solicita una parada por rampa manteniendo la corriente de sujeción.
void Tmc5160::stop()
{
    GcodePlanner::cancel();
    if (!moving || isStopping())
    {
        return;
    }

    if (reversing)
    {
        reversing = false;
        return;
    }

    const uint32_t speed = pulseSpeed();
    if (speed > 0)
    {
        portENTER_CRITICAL(&stepTimerLock);
        requestedHalfPeriod = activeHalfPeriod;
        portEXIT_CRITICAL(&stepTimerLock);
        setSpeedRamp(speed, 0, jogDecelerationMs);
        return;
    }

    portENTER_CRITICAL(&stepTimerLock);
    stopPulses(false);
    portEXIT_CRITICAL(&stepTimerLock);
}

// Detiene inmediatamente STEP, deshabilita EN y cancela el programa asociado.
void Tmc5160::disable(const char* reason)
{
    GcodePlanner::cancel();
    portENTER_CRITICAL(&stepTimerLock);
    const bool wasEnabled = outputCommanded;
    stopPulses(true);
    portEXIT_CRITICAL(&stepTimerLock);
    if (wasEnabled)
    {
        EventLog::add("Driver OFF: %s.", reason);
    }
}
