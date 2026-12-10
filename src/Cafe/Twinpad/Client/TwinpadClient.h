#pragma once

#include "Cafe/Twinpad/Core/TwinpadTypes.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Internal modules of the Twinpad split (connect/encode/pipeline/input TUs).
// They are implementation detail: the facade holds them behind unique_ptr and
// external consumers (gui, HLE, input adapters) must NOT include their
// headers — they only need TwinpadClient.h + TwinpadTypes.h.
namespace twinpad_h264
{
class TwinpadHardwareEncoder;
}
namespace twinpad_mic_channel
{
class TwinpadMicChannel;
}
namespace twinpad_keyboard_channel
{
class TwinpadKeyboardChannel;
}
namespace twinpad_video_metrics
{
class TwinpadVideoMetrics;
}
class TwinpadCameraDecoder;
class TwinpadGyroMonitor;

//! Cemu face of Twinpad: the singleton that bridges gamepad input/audio and
//! camera/mic/keyboard demands between this emulator process and the Twinpad
//! host. Transport, encoding and metrics live in the module TUs (SRP).
//!
//! Integration contract for host surfaces (menu, HLE, input adapters):
//! 1. `Start`/`Stop` own the four service loops (input, frame, video-send,
//!    audio); they are idempotent and thread-safe.
//! 2. Every publisher stores + forwards its demand or data pre-connect,
//!    so ordering between host code and the connection lifetime is free.
//! 3. Consumers poll snapshots; nothing blocks the game/render threads.
//! Ports: 8421 input / 8422 audio / 8426 media binary / 8424 e2e.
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
	//! Starts the four service loops (input, frame, video-send, audio). Idempotent.
	bool Start(bool captureGamePad);
	//! Joins every loop and closes every socket. Blocking; idempotent.
	void Stop();
	//! Called when the host app connects / disconnects a specific game.
	//! Starting a title always boots the client and requests the connection.
	void SetTitleActive(bool active);
	//! Request a connection with the host once the game has been announced
	//! to the Twinpad host over the primary port 8421.
	void RequestConnection();
	void CancelConnectionRequest();

	// --- Capture / encoder configuration (menu + HLE callers) -------------------
	//! State of the hardware encoder (true while the HW path is in use).
	bool IsHardwareEncoderActive();
	//! Reset both encoders; next frame builds a new one from scratch.
	void ResetVideoEncoder();
	//! (Re)establish the target bitrate in kbps (CR-027) or run fallback.
	void SetCaptureBitrate(uint32_t bitrateKbps);
	//! Getting back the configured bitrate (CR-027; the server may override).
	uint32_t GetCaptureBitrate() const { return m_captureBitrate.load(); }
	//! (Re)instates the target resolution of the DRC stream (CR-030; 0 = native).
	void SetCaptureResolution(uint32_t width, uint32_t height);
	uint32_t GetCaptureRequestWidth() const { return static_cast<uint32_t>(m_captureResolution.load()); }
	uint32_t GetCaptureRequestHeight() const { return static_cast<uint32_t>(m_captureResolution.load() >> 32); }
	//! Hardware acceleration preference; consumed by the next encoder build.
	void SetHardwareAccelerationEnabled(bool enabled) { m_hardwareAccelerationEnabled.store(enabled); }
	bool IsHardwareAccelerationEnabled() const { return m_hardwareAccelerationEnabled.load(); }
	//! Force a new IDR on the next frame encoded (CR-051).
	void RequestKeyframe();
	//! DRC capture enable/disable toggled from the renderer (CR-031 path).
	void SetCaptureGamePad(bool enabled) { m_captureGamePad.store(enabled); }
	bool IsCaptureEnabled() const { return m_captureGamePad.load(); }

	// --- Publishers (game data -> queues consumed by the service loops) ---------
	//! DRC second-screen pixels; encoded + relayed to the phone (CR-054 pipeline).
	void PublishGamePadFrame(std::vector<uint8_t>&& pixels, uint16_t width, uint16_t height,
		TwinpadPixelFormat format = TwinpadPixelFormat::Rgb8);
	//! AX output block -> phone speakers (CR-003 primary path).
	void PublishAudioBlock(const int16_t* samples, size_t samplesPerChannel, uint8_t channels);
	//! Rumble pattern -> phone haptics (CR-033); length 0 stops the motor.
	void PublishRumble(const uint8_t* pattern, uint8_t length);

	// --- Announce ---------------------------------------------------------------
	//! Canonical `game_announce` of the primary channel (SPEC-006 §4). CR-178:
	//! declares `input_consumption` so the host does not mirror the inputs in
	//! the virtual DualSense (SPEC-004 §8.4).
	static std::string AnnounceLine();

	// --- Camera / mic / keyboard demands ----------------------------------------
	// Store + forward the current demand to the host; safe pre-connect. The
	// static `*RequestLine` builders keep one canonical NDJSON shape per
	// demand (SPEC-006 §4), shared with the re-send after game_announce.
	//! Canonical request line for the camera demand (CR-038).
	static std::string CameraRequestLine(bool on);
	void PublishCameraRequest(bool on);
	//! Canonical request line of the mic demand (CR-035).
	static std::string MicRequestLine(bool on);
	void PublishMicRequest(bool on);
	//! Canonical request line of the keyboard (CR-044); `off` carries no text.
	static std::string KeyboardRequestLine(bool on, const std::string& textBase64Url, uint16_t maxLength);
	void PublishKeyboardRequest(bool on, const uint16_t* text, uint16_t count, uint16_t maxLength);

	// --- HLE consumers (game threads poll; nothing blocks) -----------------------
	// --- Input (VPAD) ------------------------------------------------------------
	//! Latest input state snapshot of Player 1. 0.2 s stale window for motion (CR-045).
	TwinpadInputState GetInputState() const;
	//! CR-174: snapshot of one Twinpad player (1 = VPAD 0, 2 = VPAD 1).
	TwinpadInputState GetInputState(uint8_t player) const;
	//! Gyro monitor's activity state from the same input (CR-045).
	bool HasFreshMotionInput() const;
	TwinpadFusedMotionState GetFusedMotionState() const;
	//! Motion fusion sink, driven by TwinpadGyroMonitor (consumes fresh input).
	void SetFusedMotionState(const TwinpadFusedMotionState& state);
	//! Drains this frame's pending motion samples (CR-045, one call per frame).
	std::vector<TwinpadMotionSample> DrainPendingMotionSamples();
	//! CR-174: drains only the samples of one player.
	std::vector<TwinpadMotionSample> DrainPendingMotionSamples(uint8_t player);
	//! TwinpadGyroMonitor activity demand; enabled while the game polls motion.
	static void SetGyroMonitorEnabled(bool enabled) { Instance().m_gyroMonitorEnabled.store(enabled); }
	bool IsGyroMonitorEnabled() const { return m_gyroMonitorEnabled.load(); }
	//! Motion samples captured by the input loop while the game polls motion.
	TwinpadInputState GetGyroMonitorState() const;
	// --- Keyboard (swkbd IME, CR-044) ---------------------------------------------
	//! Pops the oldest pending keyboard transition (strictly validated HLE IME).
	bool ConsumeKeyboardInput(TwinpadKeyboardPending& out);
	//! Validates one `keyboard_input` line into the pending FIFO.
	bool FeedKeyboardInput(std::string_view line);
	// --- Amiibo virtual (CR-126) ------------------------------------------------------
	//! Validates one `amiibo_tag` line and mounts/unmounts the virtual tag.
	bool FeedAmiiboTag(std::string_view line);
	//! Keeps the mounted virtual tag alive while the phone reports it present.
	void RefreshAmiiboPresence();
	//! Unmounts the virtual tag on disconnect; the per-UID copy is kept.
	void ResetAmiibo();
	// --- Mic (CR-035) ----------------------------------------------------------------
	//! Validates one `mic_chunk` line and pushes s16 samples into the queue.
	bool FeedMicChunk(std::string_view line);
	//! HLE `mic` consumer: fresh demand + fresh chunk window required (CR-035).
	bool ConsumeMicSamples(int16_t* dst, size_t count);

	// --- Connection state (menu / render threads) -------------------------------
	bool IsConnected() const { return m_connected.load(); }
	bool IsConnectionRequested() const { return m_connectionRequested.load(); }
	//! Last DRC frame delivery, for the UI "phone alive" indicator (ms epoch).
	uint64_t GetLastFrameSentMs() const { return m_lastFrameSentMs.load(); }

	// --- Shared codec helpers + encoder entry (DRC pipeline) ---------------------
	//! base64url (no padding) shared by demands/frames (CR-035/CR-044/CR-054).
	static std::string Base64Url(const uint8_t* data, size_t size);
	//! CR-030 SRGB frame nearest-neighbor rescale; no upscale; empty on size error.
	static std::vector<uint8_t> ScaleRgb(const std::vector<uint8_t>& rgb, uint16_t width,
		uint16_t height, uint16_t targetWidth, uint16_t targetHeight);
	//! Encodes one RGB8 frame to a H.264 access unit (CR-020/CR-041 contract).
	bool EncodeGamePadFrame(const std::vector<uint8_t>& rgb, uint16_t width, uint16_t height,
		TwinpadEncodedFrame& output);

	// --- Video metrics (CR-053; callers of the pipeline) ---------------------------
	void RecordVideoMetric(TwinpadVideoMetricStage stage, uint64_t elapsedNanoseconds);
	void RecordVideoEvent(TwinpadVideoMetricEvent event);

  private:
	TwinpadClient();

	// Tuning constants of the module. Public surface deliberately excludes
	// them: only the service loops (Client TUs) and the white-box test
	// friends need these values. Ports/vendor semantics per SPEC-003/006.
	static constexpr uint32_t kPrimaryPort = 8421; // input/announce/rumble/game_frame/keyboard/camera etc. (NDJSON)
	static constexpr uint32_t kAudioPort = 8422;   // game_audio_chunk / game_announce-secondary (NDJSON)
	static constexpr uint32_t kCameraPort = 8423;  // camera stream (host side); this client only receives camera_frame elsewhere
	static constexpr uint32_t kMediaPort = 8426;   // binary media (CR-054): size-prefixed 420 NV12 -> AU
	static constexpr uint32_t kE2eCaptureIpcPort = 8424; // Test-058: e2e hook capture IPC probe

	// Contract of the binary media header (CR-054), 32 bytes, little endian.
	static constexpr uint32_t kMediaMagic = 0x5457; // 'TW'
	static constexpr uint16_t kMediaVersion = 1;
	static constexpr uint16_t kMediaHeaderSize = 32;

	static constexpr size_t kMicChunkByteLimit = 64;       // base64url de <= 48 bytes PCM por linea NDJSON
	static constexpr size_t kMicBytesPerChunk = 48;        // PCM s16le mono: 24 muestras por chunk
	static constexpr int kMicChunkSendIntervalMs = 5;      // ~4.8 kHz de entrega minima para el demand pipeline
	static constexpr size_t kMicRequestResendIntervalUs = 250000; // 250 ms entre reenvios de mic_request
	static constexpr int kVideoMetricLogIntervalMs = 5000; // ventana del summary de metricas de video
	static constexpr uint32_t kRetryIntervalMs = 2000;     // backoff de reconexion (input loop)
	static constexpr int kFrameRepeatIntervalMs = 100;     // ventana de repeticion del ultimo frame (CR-036)
	static constexpr uint32_t kEncoderNominalFps = 60;     // cadencia nominal del encode (CR-029)
	static constexpr uint32_t kIdrIntervalMs = 2000;       // periodo maximo entre IDR
	static constexpr size_t kMotionQueueMaxSamples = 32;   // cola de muestras motion del input loop (CR-045)
	static constexpr size_t kVideoSendQueueMaxLines = 4;   // drop-old del pipeline de video (CR-054)
	static constexpr uint32_t kGyroLogReportInterval = 10; // cada N seq de motion valido, linea de diagnostico

	// CR-1a (desacoplamiento): el TU core enlaza el predicado a
	// CafeSystem::IsTitleRunning(); los tests pueden inyectar un stub.
	void SetTitleRunningPredicate(std::function<bool()> predicate) { m_titleRunningPredicate = std::move(predicate); }

	// Thread loops --------------------------------------------------------------
	void InputLoop();     //!< Connects to 8421, parses input_report lines.
	void FrameLoop();     //!< RGB convert / scale / encode the DRC frame.
	void VideoSendLoop(); //!< Sends encoded AU to 8426 (or NDJSON fallback).
	void AudioLoop();     //!< Drains audio queue and sends to 8422.

	// Connection helpers -------------------------------------------------------
	bool ConnectPrimary(); //!< socket + game_announce + camera/mic/keyboard request resend
	bool ConnectAudio();   //!< Secondary socket on 8422.
	bool ConnectMedia();   //!< Binary 8426 (CR-054); optional (rich server only).
	void CloseMedia();     //!< Closes 8426 (idempotent).
	bool SendMediaFrame(const TwinpadQueuedAu& au); //!< One AU over the binary channel.
	bool SendLine(std::intptr_t socket, const std::string& line); //!< NDJSON single line + LF.
	bool SendBytes(std::intptr_t socket, const char* data, size_t size); //!< Raw bytes (media channel).

	// Encoder / pipeline helpers ------------------------------------------------
	void FlushVideoMetricsIfDue();
	//! CR-147: encola la linea `video_stage_stats` del HUD con los detalles
	//! vivos y las etapas/eventos de la ultima ventana cerrada.
	void SendVideoStageStatsLine();
	//! CR-147: reinicia la ventana de metricas al recrear el encoder, para que
	//! las etapas y `hw` de una misma linea describan el mismo backend.
	void RestartVideoMetricsWindow();
	//! Common motion state reset for disconnect/reconnect paths (CR-045).
	void ResetInputMotionState();

	// Members: ports / socket / queue state. All of them private.
	std::thread m_audioThread;
	std::thread m_frameThread;
	std::thread m_inputThread;
	std::thread m_videoSendThread;

	std::atomic<bool> m_running{false};
	std::mutex m_lifecycleMutex;

	// Verdad del titulo HLE activo; nulo = asumir activo (modo tests).
	bool TitleRunning() const { return !m_titleRunningPredicate || m_titleRunningPredicate(); }
	std::function<bool()> m_titleRunningPredicate;

	std::atomic<bool> m_titleActive{false};
	std::atomic<bool> m_connectionRequested{false};
	std::atomic<bool> m_captureGamePad{true};
	std::atomic<bool> m_connected{false};
	std::atomic<bool> m_mediaConnected{false};
	std::atomic<bool> m_gyroMonitorEnabled{false};
	std::atomic<bool> m_hardwareAccelerationEnabled{true};
	std::atomic<uint32_t> m_captureBitrate{4000}; // CR-027; server can override
	// Atomic packed pair: width and height always switch as one resolution.
	std::atomic<uint64_t> m_captureResolution{0}; // CR-030 native when 0

	// Sockets (transport module); the transport owns socket semantics.
	std::intptr_t m_primarySocket = -1;
	std::intptr_t m_audioSocket = -1;
	std::intptr_t m_mediaSocket = -1;
	mutable std::mutex m_primarySocketMutex;
	mutable std::mutex m_audioSocketMutex;
	mutable std::mutex m_mediaSocketMutex;

	// Input state --------------------------------------------------------------
	// CR-045: la cola motion vive con el resto del estado de input.
	mutable std::mutex m_inputMutex;
	// CR-174: un estado y una serie `seq` por jugador (VPAD 0/1).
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
	// CR-035: cuando el toggle cambia, el canal mic refresca su demand line
	// (see twinpad_mic_channel). It also bumps the sequence counter.
	std::atomic<uint64_t> m_micDemandToggleCount{0};

	// Queues -------------------------------------------------------------------
	std::mutex m_frameQueueMutex;
	std::condition_variable m_frameQueueChanged;
	std::vector<uint8_t> m_pendingFrame;
	uint16_t m_pendingFrameWidth = 0;
	uint16_t m_pendingFrameHeight = 0;
	TwinpadPixelFormat m_pendingFrameFormat = TwinpadPixelFormat::Rgb8;
	bool m_hasPendingFrame = false;
	std::vector<uint8_t> m_lastFrameRgb;
	uint16_t m_lastFrameWidth = 0;
	uint16_t m_lastFrameHeight = 0;
	// CR-075: resolución de entrada (fuente DRC del juego, pre-escala) para
	// la línea video_stage_stats del HUD; la de salida es m_lastFrame*.
	// Solo FrameLoop los escribe y lee (mismo hilo, sin cerrojos).
	uint16_t m_lastSourceWidth = 0;
	uint16_t m_lastSourceHeight = 0;

	std::mutex m_audioQueueMutex;
	std::condition_variable m_audioQueueChanged;
	std::deque<std::vector<int16_t>> m_audioQueue;

	std::mutex m_videoSendQueueMutex;
	std::condition_variable m_videoSendQueueChanged;
	std::deque<TwinpadQueuedAu> m_videoSendQueue;

	std::atomic<uint64_t> m_frameNumber{0};
	std::atomic<uint64_t> m_audioSequence{0};
	std::atomic<uint64_t> m_lastFrameSentMs{0};

	// Encoder -------------------------------------------------------------------
	std::mutex m_encoderMutex;
	// Legacy: software OpenH264 (void* ISVCEncoder) when HW is missing.
	void* m_videoEncoder = nullptr;
	// Hardware encoder backing structure (ffmpeg based, opaque here).
	std::unique_ptr<twinpad_h264::TwinpadHardwareEncoder> m_hardwareVideoEncoder;
	// Encoder configuration set by ResetVideoEncoder()/EncodeGamePadFrame().
	uint16_t m_encoderWidth = 0;
	uint16_t m_encoderHeight = 0;
	uint32_t m_encoderBitrateKbps = 0;
	uint32_t m_encoderNominalFps = 0;
	bool m_encoderHardwareActive = false;
	bool m_encoderHardwarePreference = true;
	uint64_t m_encoderFrameIndex = 0;
	std::atomic<bool> m_forceNextIdr{true};
	uint64_t m_lastIdrTimestampUs = 0;
	uint64_t m_encoderEpochUs = 0;
	// CR-105: correccion del rate-control si el framerate del encoder deriva.
	uint64_t m_lastEncoderRecreateUs = 0;
	uint32_t m_cadenceDriftFrames = 0;

	// Receive state ---------------------------------------------------------------
	std::string m_receiveBuffer;

	// Encoder scratch --------------------------------------------------------------
	std::vector<uint8_t> m_yuvBuffer;      // CR-043: I420/NV12 staging buffer
	std::deque<uint64_t> m_encodeStampsUs; // CR-030: cadencia real de emision
	static constexpr size_t kCadenceWindowFrames = 12;

	// Forwarded modules -----------------------------------------------------------
	std::unique_ptr<twinpad_mic_channel::TwinpadMicChannel> m_micChannel;
	std::unique_ptr<twinpad_keyboard_channel::TwinpadKeyboardChannel> m_keyboardChannel;
	std::unique_ptr<twinpad_video_metrics::TwinpadVideoMetrics> m_videoMetrics;
	// CR-147: ultima linea del HUD enviada (ms) y etapas/eventos de la ultima
	// ventana cerrada; solo las toca el hilo del FrameLoop.
	uint64_t m_lastHudSentMs = 0;
	std::string m_hudStagesJson;
	std::string m_hudEventsJson;
};

// CR-105: la cadencia que abre el encoder es, en h264_vaapi, el presupuesto
// por frame (bits_per_frame = bit_rate / framerate). Se estima con mediana para
// que un tiron aislado no la fije, y se corrige solo si deriva de forma
// sostenida y fuera del enfriamiento.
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

// Free-function tests (white-box friends). They live outside the class so
// they can reach both the client and its module members.
void TwinpadClient_cadence_test();
void TwinpadClient_base64url_test();
void TwinpadClient_h264_encoder_test();
void TwinpadClient_hardware_encoder_test();
void TwinpadGyroMonitor_test();
void TwinpadMotionMapper_test();
void TwinpadMotionQueue_test();
void TwinpadClient_mic_test();
void TwinpadClient_keyboard_test();
void TwinpadClient_camera_request_test();
void TwinpadClient_drc_scale_test();
