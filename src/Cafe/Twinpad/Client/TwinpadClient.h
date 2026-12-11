#pragma once

#include "Cafe/Twinpad/Core/TwinpadTypes.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// Internal modules of the Twinpad adaptador (métricas del HUD). Son detalle de
// implementación: la fachada las guarda tras unique_ptr y los consumidores
// externos (gui, HLE, adaptadores de input) solo necesitan TwinpadClient.h +
// TwinpadTypes.h. Los canales del wire (teclado, NFC, rumble, audio) los lleva
// el SDK desde CR-184.
namespace twinpad_video_metrics
{
class TwinpadVideoMetrics;
}

struct twinpad_client;
struct twinpad_input;
struct twinpad_nfc_tag;

//! Cemu face of Twinpad: the singleton that bridges gamepad input/audio and
//! camera/mic/keyboard demands between this emulator process and the Twinpad
//! host.
//!
//! Desde CR-182 el wire, el socket, el encoder (hardware/OpenH264), el canal
//! media binario 8426 y el audio 8422 viven en `client-sdk`; este adaptador
//! solo conserva lo suyo: captura del DRC, mapeo de input, fusión de motion,
//! canal de cámara, canales de mic/teclado/amiibo y métricas por etapa.
class TwinpadClient
{
	friend void TwinpadGyroMonitor_test();
	friend void TwinpadMotionMapper_test();
	friend void TwinpadMotionQueue_test();
	friend void TwinpadClient_mic_test();
	friend void TwinpadClient_keyboard_test();
	friend void TwinpadClient_camera_request_test();
	friend void TwinpadClient_drc_scale_test();

  public:
	//! Thread-safe access to the singleton instance.
	static TwinpadClient& Instance();

	~TwinpadClient();

	// --- Lifecycle (menu / CafeSystem) -----------------------------------------
	//! Arranca el cliente del SDK y su hilo de sondeo. Idempotente.
	bool Start(bool captureGamePad);
	//! Detiene el cliente, cierra la conexión y une el hilo. Idempotente.
	void Stop();
	//! Called when the host app connects / disconnects a specific game.
	void SetTitleActive(bool active);
	void RequestConnection();
	void CancelConnectionRequest();

	// --- Capture / encoder configuration (menu + HLE callers) -------------------
	//! Estado del backend por hardware que reporta el SDK (CR-020/CR-041).
	bool IsHardwareEncoderActive();
	//! Reinicia el encoder del SDK; el siguiente frame vuelve a pedir IDR.
	void ResetVideoEncoder();
	//! Bitrate objetivo en kbps (CR-027); lo aplica el SDK con `video_config`.
	void SetCaptureBitrate(uint32_t bitrateKbps);
	uint32_t GetCaptureBitrate() const { return m_captureBitrate.load(); }
	//! Resolución de emisión del DRC (CR-030; 0 = nativa).
	void SetCaptureResolution(uint32_t width, uint32_t height);
	uint32_t GetCaptureRequestWidth() const { return static_cast<uint32_t>(m_captureResolution.load()); }
	uint32_t GetCaptureRequestHeight() const { return static_cast<uint32_t>(m_captureResolution.load() >> 32); }
	//! Preferencia de aceleración por hardware; el SDK recrea el encoder.
	void SetHardwareAccelerationEnabled(bool enabled);
	bool IsHardwareAccelerationEnabled() const { return m_hardwareAccelerationEnabled.load(); }
	//! Force a new IDR on the next frame encoded (CR-051).
	void RequestKeyframe();
	void SetCaptureGamePad(bool enabled) { m_captureGamePad.store(enabled); }
	bool IsCaptureEnabled() const { return m_captureGamePad.load(); }

	// --- Publishers (game data -> SDK) ------------------------------------------
	//! DRC second-screen pixels; el SDK encuadra, codifica y relaya.
	void PublishGamePadFrame(std::vector<uint8_t>&& pixels, uint16_t width, uint16_t height,
		TwinpadPixelFormat format = TwinpadPixelFormat::Rgb8);
	//! AX output block -> phone speakers (CR-003 primary path).
	void PublishAudioBlock(const int16_t* samples, size_t samplesPerChannel, uint8_t channels);
	//! Rumble pattern -> phone haptics (CR-033); length 0 stops the motor.
	void PublishRumble(const uint8_t* pattern, uint8_t length);

	// --- Announce ---------------------------------------------------------------
	static std::string AnnounceLine();

	// --- Camera / mic / keyboard demands ----------------------------------------
	static std::string CameraRequestLine(bool on);
	void PublishCameraRequest(bool on);
	static std::string MicRequestLine(bool on);
	void PublishMicRequest(bool on);
	// CR-184: el SDK serializa el `keyboard_request` (texto UTF-8 en base64url)
	// y lo reenvía al reconectar; aquí solo se declara la demanda.
	static std::string KeyboardRequestLine(bool on, const char* textUtf8, unsigned textLength,
		unsigned maxLength);
	void PublishKeyboardRequest(bool on, const uint16_t* text, uint16_t count, uint16_t maxLength);

	// --- HLE consumers (game threads poll; nothing blocks) -----------------------
	TwinpadInputState GetInputState() const;
	TwinpadInputState GetInputState(uint8_t player) const;
	bool HasFreshMotionInput() const;
	TwinpadFusedMotionState GetFusedMotionState() const;
	void SetFusedMotionState(const TwinpadFusedMotionState& state);
	std::vector<TwinpadMotionSample> DrainPendingMotionSamples();
	std::vector<TwinpadMotionSample> DrainPendingMotionSamples(uint8_t player);
	static void SetGyroMonitorEnabled(bool enabled) { Instance().m_gyroMonitorEnabled.store(enabled); }
	bool IsGyroMonitorEnabled() const { return m_gyroMonitorEnabled.load(); }
	TwinpadInputState GetGyroMonitorState() const;
	// CR-184: transiciones que validó el SDK, adaptadas al form del emulador.
	bool ConsumeKeyboardInput(TwinpadKeyboardPending& out);
	// CR-184: lectura NFC validada por el SDK, montada en el HLE `nn::nfp`.
	bool ApplyAmiiboTag(const twinpad_nfc_tag& tag);
	void RefreshAmiiboPresence();
	void ResetAmiibo();
	// CR-183: PCM del SDK. Devuelve false mientras la cola no tenga el colchón
	// de jitter (30 ms), para que el HLE `mic` caiga a su fuente local.
	bool ConsumeMicSamples(int16_t* dst, size_t count);

	// --- Connection state (menu / render threads) -------------------------------
	bool IsConnected() const { return m_connected.load(); }
	bool IsConnectionRequested() const { return m_connectionRequested.load(); }
	uint64_t GetLastFrameSentMs() const { return m_lastFrameSentMs.load(); }

	// --- Shared codec helpers ----------------------------------------------------
	static std::string Base64Url(const uint8_t* data, size_t size);
	static std::vector<uint8_t> ScaleRgb(const std::vector<uint8_t>& rgb, uint16_t width,
		uint16_t height, uint16_t targetWidth, uint16_t targetHeight);

	// --- Video metrics (CR-053; callers of the pipeline) -------------------------
	void RecordVideoMetric(TwinpadVideoMetricStage stage, uint64_t elapsedNanoseconds);
	void RecordVideoEvent(TwinpadVideoMetricEvent event);

  private:
	TwinpadClient();

	//! Bucle del adaptador: sondea input y líneas del SDK, repite el último
	//! frame cada 100 ms (CR-036) y mantiene viva la presencia del amiibo.
	void PollLoop();
	void ApplyInputSnapshot(const twinpad_input& input);
	void DispatchLine(const std::string& line);
	void PublishPendingRepeat();
	void ResendDemandsAfterConnect();
	bool SendLine(const std::string& line);

	//! CR-1a: el TU core enlaza el predicado a CafeSystem::IsTitleRunning().
	void SetTitleRunningPredicate(std::function<bool()> predicate) { m_titleRunningPredicate = std::move(predicate); }
	bool TitleRunning() const { return !m_titleRunningPredicate || m_titleRunningPredicate(); }

	// CR-045: cola de muestras motion drenada por el VPAD (drop-old).
	static constexpr size_t kMotionQueueMaxSamples = 32;
	static constexpr uint32_t kGyroLogReportInterval = 10;
	static constexpr int kFrameRepeatIntervalMs = 100;
	static constexpr uint32_t kVideoMetricLogIntervalMs = 5000;

	std::atomic<bool> m_running{false};
	std::mutex m_lifecycleMutex;
	std::thread m_pollThread;

	std::function<bool()> m_titleRunningPredicate;
	std::atomic<bool> m_titleActive{false};
	std::atomic<bool> m_connectionRequested{false};
	std::atomic<bool> m_captureGamePad{true};
	std::atomic<bool> m_connected{false};
	std::atomic<bool> m_gyroMonitorEnabled{false};
	std::atomic<bool> m_hardwareAccelerationEnabled{true};
	std::atomic<uint32_t> m_captureBitrate{4000};
	std::atomic<uint64_t> m_captureResolution{0};
	std::atomic<uint64_t> m_lastFrameSentMs{0};

	// Cliente del SDK (C ABI). Nulo mientras no hay título activo.
	mutable std::mutex m_sdkMutex;
	twinpad_client* m_sdk = nullptr;

	// Input state ---------------------------------------------------------------
	mutable std::mutex m_inputMutex;
	std::array<TwinpadInputState, 2> m_inputStates{};
	std::array<bool, 2> m_hasInputSeq{};
	std::vector<TwinpadMotionSample> m_pendingMotionSamples;
	TwinpadInputState m_gyroMonitorState;
	TwinpadFusedMotionState m_fusedMotionState;
	std::chrono::steady_clock::time_point m_lastMotionReceived{};
	bool m_hasFreshMotionInput = false;
	bool m_hasMotionTimestamp = false;
	uint64_t m_lastMotionTimestampUs = 0;
	bool m_hasGyroMonitorState = false;

	// Camera / mic / keyboard demand state -------------------------------------
	std::atomic<bool> m_cameraDemandOn{false};
	std::atomic<bool> m_micDemandOn{false};
	std::atomic<bool> m_keyboardDemandOn{false};

	// Repetición del último frame (CR-036) ---------------------------------------
	std::mutex m_frameMutex;
	std::vector<uint8_t> m_lastFrameRgba;
	uint16_t m_lastFrameWidth = 0;
	uint16_t m_lastFrameHeight = 0;
	std::chrono::steady_clock::time_point m_lastFramePublished{};
	bool m_hasLastFrame = false;

	// Forwarded modules ----------------------------------------------------------
	std::unique_ptr<twinpad_video_metrics::TwinpadVideoMetrics> m_videoMetrics;
	uint64_t m_lastHudSentMs = 0;
	std::string m_hudStagesJson;
	std::string m_hudEventsJson;
};

// CR-105: la cadencia que abre el encoder (bits_per_frame en h264_vaapi) se
// estima con mediana para que un tirón aislado no la fije.
namespace twinpad_cadence
{
	constexpr size_t kMinSamples = 5;
	constexpr uint32_t kDriftFrames = 90;
	constexpr uint64_t kRecreateCooldownUs = 10000000;

	uint16_t EstimateFps(const std::deque<uint64_t>& stampsUs, uint16_t fallbackFps);
	bool CadenceOff(uint32_t encoderFps, uint16_t cadenceFps);
	bool DriftNeedsRecreate(uint32_t encoderFps, uint16_t cadenceFps, uint32_t driftFrames,
		uint64_t sinceRecreateUs);
}

// Free-function tests (white-box friends).
void TwinpadClient_cadence_test();
void TwinpadClient_base64url_test();
void TwinpadGyroMonitor_test();
void TwinpadMotionMapper_test();
void TwinpadMotionQueue_test();
void TwinpadClient_mic_test();
void TwinpadClient_keyboard_test();
void TwinpadClient_camera_request_test();
void TwinpadClient_drc_scale_test();
void TwinpadClient_announce_test();
void TwinpadClient_hud_line_test();
void TwinpadCameraDecoder_camera_frame_test();
