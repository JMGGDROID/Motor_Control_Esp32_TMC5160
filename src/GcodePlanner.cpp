// Planifica y ejecuta destinos absolutos que el navegador traduce desde código G.
#include "GcodePlanner.h"
#include "Tmc5160.h"

#include "Uptime.h"

#include <algorithm>
#include <cmath>
#include <esp_heap_caps.h>
#include <new>

namespace GcodePlanner
{
namespace
{
// Cada destino conserva su velocidad máxima en micropasos por segundo, velocidad de entrada y línea del editor.
// Se intenta reservar la tabla en PSRAM y se recurre a RAM interna si falla.
struct Move
{
    static void* operator new[](size_t bytes, const std::nothrow_t&) noexcept
    {
        void* buffer = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        return buffer ? buffer : heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }

    static void operator delete[](void* buffer) noexcept
    {
        heap_caps_free(buffer);
    }

    int32_t targetUnits;
    uint32_t speed;
    uint32_t entrySpeed;
    uint16_t line;
};

Move* moves = nullptr;
unsigned capacity = 0;
unsigned count = 0;
unsigned current = 0;
unsigned groupEnd = 0;
unsigned currentLine = 0;
int64_t groupStart = 0;
int64_t segmentStart = 0;
int direction = 0;
uint32_t ramp = 0;
uint32_t deceleration = 0;
uint32_t uploadRevision = 0;
unsigned long lastActivity = 0;
State programState = State::idle;

int sign(int64_t delta)
{
    return (delta > 0) - (delta < 0);
}

double pulses(int64_t distance)
{
    return double(distance) * Tmc5160::microsteps() / Tmc5160::positionUnitsPerStep;
}

// Aplica la relación v² = v₀² + 2·a·d. El factor 1000 convierte la duración de la rampa de ms a segundos.
double reachable(uint32_t boundarySpeed, uint32_t speed, double distance, uint32_t time)
{
    return std::sqrt(double(boundarySpeed) * boundarySpeed + 2000.0 * speed * distance / time);
}

void finish(State result)
{
    programState = result;
    discard();
}

// Agrupa destinos consecutivos en el mismo sentido para atravesar sus límites sin detener el eje.
// La pasada hacia atrás limita la velocidad por frenado y la pasada hacia delante por aceleración disponible.
void startGroup(int64_t position)
{
    groupStart = segmentStart = position;
    direction = current < count ? sign(moves[current].targetUnits - position) : 0;
    if (direction == 0)
    {
        finish(State::complete);
        return;
    }

    groupEnd = current + 1;
    while (groupEnd < count && sign(int64_t(moves[groupEnd].targetUnits) -
                                   moves[groupEnd - 1].targetUnits) == direction)
    {
        ++groupEnd;
    }

    // Calcula las velocidades de entrada que permiten frenar antes de la próxima
    // reducción de avance, inversión de sentido o fin de programa.
    uint32_t exitSpeed = 0;
    for (unsigned i = groupEnd; i-- > current;)
    {
        auto& move = moves[i];
        const int64_t origin = i == current ? groupStart : moves[i - 1].targetUnits;
        move.entrySpeed = std::min(double(move.speed),
            reachable(exitSpeed, move.speed, pulses(direction * (move.targetUnits - origin)), deceleration));
        exitSpeed = move.entrySpeed;
    }
    moves[current].entrySpeed = 0;
    for (unsigned i = current + 1; i < groupEnd; ++i)
    {
        const auto& previous = moves[i - 1];
        const int64_t origin = i == current + 1 ? groupStart : moves[i - 2].targetUnits;
        moves[i].entrySpeed = std::min(double(moves[i].entrySpeed), std::min(double(previous.speed),
            reachable(previous.entrySpeed, previous.speed,
                      pulses(direction * (previous.targetUnits - origin)), ramp)));
    }

    currentLine = moves[current].line;
    if (!Tmc5160::movePlanned(moves[groupEnd - 1].targetUnits,
                              moves[current].speed, ramp, deceleration))
    {
        finish(State::interrupted);
    }
}
}

// Reserva capacidad para una carga nueva y vincula sus bloques a una revisión del estado del eje.
bool prepare(unsigned size, uint32_t revision)
{
    if (programState == State::running || size == 0 || size > maxMoves) return false;
    discard();
    moves = new (std::nothrow) Move[size];
    if (!moves) return false;
    capacity = size;
    uploadRevision = revision;
    lastActivity = millis();
    return true;
}

// Valida posición, velocidad y orden de las líneas antes de incorporar el destino a la carga.
bool append(int32_t units, uint32_t speed, uint16_t sourceLine)
{
    constexpr int32_t limit = Tmc5160::maxPositionSteps * Tmc5160::positionUnitsPerStep;
    if (programState == State::running || count >= capacity || units < -limit || units > limit ||
        speed < Tmc5160::minJogSpeed || speed > Tmc5160::maxJogSpeed() ||
        sourceLine == 0 || (count && sourceLine <= moves[count - 1].line))
    {
        return false;
    }
    moves[count++] = {units, speed, 0, sourceLine};
    lastActivity = millis();
    return true;
}

unsigned loaded() { return count; }

// Comprueba que la carga está completa, que el driver puede moverse y que cada destino cae en un micropaso alcanzable.
// Elimina destinos repetidos antes de calcular el primer grupo.
bool start(uint32_t revision, uint32_t rampMs, uint32_t decelerationMs)
{
    const auto driver = Tmc5160::status();
    if (programState == State::running || count == 0 || count != capacity || revision != uploadRevision ||
        !Tmc5160::isEnabled() || Tmc5160::isMoving() || Tmc5160::silentInitializing() ||
        !driver.responding || driver.overtemperature || driver.driverError || driver.shortCircuit ||
        rampMs < Tmc5160::minRampMs || rampMs > Tmc5160::maxRampMs ||
        decelerationMs < Tmc5160::minRampMs || decelerationMs > Tmc5160::maxRampMs)
    {
        return false;
    }

    const int64_t position = Tmc5160::position().units;
    const uint32_t maxSpeed = Tmc5160::maxJogSpeed();
    const int32_t unitsPerPulse = Tmc5160::positionUnitsPerStep / Tmc5160::microsteps();
    for (unsigned i = 0; i < count; ++i)
    {
        if (moves[i].speed > maxSpeed || (moves[i].targetUnits - position) % unitsPerPulse != 0)
            return false;
    }

    unsigned used = 0;
    int64_t previous = position;
    for (unsigned i = 0; i < count; ++i)
    {
        if (moves[i].targetUnits != previous)
        {
            previous = moves[i].targetUnits;
            moves[used++] = moves[i];
        }
    }

    count = used;
    current = 0;
    currentLine = 0;
    ramp = rampMs;
    deceleration = decelerationMs;
    lastActivity = millis();
    programState = State::running;
    startGroup(position);
    return programState != State::interrupted;
}

// Libera una carga pendiente o finalizada. Durante la ejecución la tabla debe seguir disponible para el perfil.
void discard()
{
    if (programState == State::running) return;
    delete[] moves;
    moves = nullptr;
    capacity = count = 0;
}

void cancel()
{
    if (programState == State::running) finish(State::interrupted);
    else discard();
}

// Caduca las cargas incompletas y supervisa el movimiento en curso.
// Cuando el eje se detiene, comprueba el destino del grupo antes de pasar al siguiente.
void update()
{
    if (programState != State::running)
    {
        if (moves && millis() - lastActivity >= 10000) discard();
        return;
    }
    const auto driver = Tmc5160::status();
    if (!Tmc5160::isEnabled() || !driver.responding || driver.overtemperature ||
        driver.driverError || driver.shortCircuit || millis() - lastActivity >= 3000)
    {
        Tmc5160::disable("programa G interrumpido por diagnóstico o falta de renovación");
        return;
    }
    if (Tmc5160::isMoving()) return;

    const auto position = Tmc5160::position().units;
    if (position != moves[groupEnd - 1].targetUnits)
    {
        finish(State::interrupted);
        return;
    }
    current = groupEnd;
    startGroup(position);
}

// Renueva tanto el permiso del programa como el plazo de movimiento que vigila el driver.
bool renew()
{
    if (programState != State::running || millis() - lastActivity >= 3000) return false;
    lastActivity = millis();
    Tmc5160::renewJog();
    return true;
}

State state() { return programState; }
unsigned line() { return currentLine; }

// Identifica el tramo actual a partir de la posición y devuelve la menor velocidad permitida por avance, aceleración y frenado.
uint32_t profileSpeed(int64_t positionUnits)
{
    while (current + 1 < groupEnd && direction * (positionUnits - moves[current].targetUnits) >= 0)
    {
        segmentStart = moves[current++].targetUnits;
    }
    const auto& move = moves[current];
    currentLine = move.line;
    const double travelled = pulses(direction * (positionUnits - segmentStart));
    const double remaining = std::max(0.0, pulses(direction * (move.targetUnits - positionUnits)));
    const uint32_t exitSpeed = current + 1 < groupEnd ? moves[current + 1].entrySpeed : 0;
    const double accelerating = reachable(move.entrySpeed, move.speed, std::max(1.0, travelled), ramp);
    const double braking = reachable(exitSpeed, move.speed, remaining, deceleration);
    return std::min(double(move.speed), std::min(accelerating, braking));
}
}
