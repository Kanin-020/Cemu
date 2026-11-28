#pragma once

#include "Cafe/Twinpad/Core/TwinpadTypes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

// Metricas por etapa del pipeline de video del modulo Twinpad (CR-053):
// contadores atomicos sin bloqueo y una ventana de reporte compartida con
// el canal primario (la MISMA pasada de exchange alimenta el log y la
// linea `video_stage_stats`). Transplante del flush del cliente original.

namespace twinpad_video_metrics
{

constexpr uint64_t kReportIntervalMs = 5'000;
// CR-147: cadencia del refresco de detalles del HUD (backend, resoluciones).
// La ventana de 5 s sigue siendo la del log `[TwinpadPerf]`.
constexpr uint64_t kHudRefreshIntervalMs = 1'000;
// CR-053: las rafagas de eventos no deben dominar la ventana; mas alla
// del tope el contador se recorta al reportarlo.
constexpr uint64_t kReportCountCap = 100000;

struct FlushResult
{
	std::string summary;      // "[TwinpadPerf] window_ms=..." (log Force)
	std::string stagesJson;
	std::string eventsJson;
};

class TwinpadVideoMetrics
{
public:
	void RecordStage(TwinpadVideoMetricStage stage, uint64_t elapsedNanoseconds);
	void RecordEvent(TwinpadVideoMetricEvent event);

	// Ventana de 5 s (CR-053): hace exchange(0) de TODOS los contadores
	// (una sola pasada) y devuelve el summary del log con las lineas
	// stagesJson/eventsJson separadas; el cliente decide si encola la
	// linea `video_stage_stats` (recordar: el canal media nunca la ve).
	// Devuelve falso si la ventana no vence todavia este tick.
	bool FlushIfDue(FlushResult& out);

	// CR-147: descarta la ventana en curso y reinicia su reloj. Se llama al
	// recrear el encoder (dimensiones, bitrate, preferencia HW o fallback) para
	// que las etapas que acompana a `hw` describan solo el backend vigente.
	void RestartWindow();

private:
	std::array<std::atomic<uint64_t>, static_cast<size_t>(TwinpadVideoMetricStage::COUNT)> m_stageCounts{};
	std::array<std::atomic<uint64_t>, static_cast<size_t>(TwinpadVideoMetricStage::COUNT)> m_stageNanoseconds{};
	std::array<std::atomic<uint64_t>, static_cast<size_t>(TwinpadVideoMetricStage::COUNT)> m_stageMaxNanoseconds{};
	std::array<std::atomic<uint64_t>, static_cast<size_t>(TwinpadVideoMetricEvent::COUNT)> m_eventCounts{};
	std::atomic<uint64_t> m_lastLogMs{};
	std::mutex m_mutex;
};

// CR-147: reloj comun (steady_clock) de ventana y refresco del HUD.
uint64_t NowMs();

// CR-147: linea `video_stage_stats` del HUD — detalles vivos (backend y
// resoluciones) con las etapas/eventos de la ultima ventana cerrada. Unica
// construccion de la linea (SPEC-002 R26).
std::string BuildStatsLine(uint64_t windowMs, bool hardwareActive, uint16_t inputWidth,
	uint16_t inputHeight, uint16_t outputWidth, uint16_t outputHeight, const std::string& stagesJson,
	const std::string& eventsJson);

// CR-147: true si toca reenviar los detalles del HUD (>= 1 s desde el ultimo).
bool HudRefreshDue(uint64_t nowMs, uint64_t lastSentMs);

} // namespace twinpad_video_metrics
