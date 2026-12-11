#include "Cafe/Twinpad/Client/TwinpadClient.h"
#include "Cafe/CafeSystem.h"

#include "Cafe/Twinpad/Core/TwinpadBase64.h"
#include "Cafe/Twinpad/Core/TwinpadVideoMetrics.h"
#include "Cafe/Twinpad/Video/TwinpadCameraDecoder.h"
#include "Cafe/Twinpad/Video/TwinpadYuvConvert.h"

#include "twinpad_client.h"

#include "Common/precompiled.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <unordered_set>

// ---------------------------------------------------------------------------
// Adaptador fino de Cemu sobre `client-sdk` (CR-182): el wire, el socket, el
// encoder (hardware/OpenH264), el canal media 8426 y el audio 8422 los lleva
// la librería. Este TU conserva lo propio de Cemu: captura del DRC con su
// conversión de formato, repetición del último frame (CR-036), mapeo de
// input, cola de motion (CR-045), canales de cámara/NFC/teclado y las métricas
// por etapa del HUD (CR-053/CR-147).
// ---------------------------------------------------------------------------

namespace
{

constexpr const char* kGameId = "cemu";
constexpr const char* kGameName = "Cemu (experimental)";
constexpr const char* kCapabilities = "\"second_screen\",\"audio\",\"input_consumption\"";

// CR-036/CR-183: el SDK entrega el PCM crudo a 32 kHz; Cemu conserva su
// colchón de 30 ms (960 muestras) para que un AX de 3 ms no caiga al
// micrófono del PC en cada frontera de bloque del teléfono.
constexpr unsigned kMicSampleRate = 32000;
constexpr unsigned long kMicCushionSamples = 960;

std::string LineType(const std::string& line)
{
	const auto key = line.find("\"type\"");
	if (key == std::string::npos)
		return {};
	const auto colon = line.find(':', key);
	if (colon == std::string::npos)
		return {};
	const auto quote = line.find('"', colon + 1);
	if (quote == std::string::npos)
		return {};
	const auto end = line.find('"', quote + 1);
	if (end == std::string::npos)
		return {};
	return line.substr(quote + 1, end - quote - 1);
}

// CR-050: volcado del primer RGB convertido de cada clave (formato,w,h) a
// TWINPAD_CAPTURE_DUMP_DIR (máx. 6 dumps por sesión); evidencia de
// canal/gamma/pitch sin tocar la ruta de producción.
void TwinpadCaptureDump(const std::vector<uint8_t>& rgb, uint16_t width, uint16_t height,
	TwinpadPixelFormat format)
{
	static std::unordered_set<uint64_t> dumpedKeys;
	static uint32_t dumpCount = 0;
	if (dumpCount >= 6)
		return;
	const char* dumpDir = std::getenv("TWINPAD_CAPTURE_DUMP_DIR");
	if (!dumpDir)
		return;
	const uint64_t key = (static_cast<uint64_t>(width) << 24) | (static_cast<uint64_t>(height) << 8)
		| static_cast<uint64_t>(static_cast<uint8_t>(format));
	if (!dumpedKeys.insert(key).second)
		return;
	++dumpCount;
	const std::filesystem::path path = std::filesystem::path(dumpDir)
		/ ("twinpad-frame-" + std::to_string(width) + "x" + std::to_string(height) + ".ppm");
	std::error_code errorCode;
	std::filesystem::create_directories(std::filesystem::path(dumpDir), errorCode);
	std::ofstream file(path, std::ios::binary);
	if (!file.is_open())
		return;
	file << "P6\n" << width << " " << height << "\n255\n";
	file.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
}

} // namespace

namespace twinpad_cadence
{
uint16_t EstimateFps(const std::deque<uint64_t>& stampsUs, uint16_t fallbackFps)
{
	if (stampsUs.size() < kMinSamples)
		return fallbackFps;
	std::vector<uint64_t> intervals;
	intervals.reserve(stampsUs.size() - 1);
	for (size_t index = 1; index < stampsUs.size(); ++index)
		intervals.push_back(stampsUs[index] - stampsUs[index - 1]);
	std::sort(intervals.begin(), intervals.end());
	const uint64_t medianUs = intervals[intervals.size() / 2];
	if (medianUs == 0)
		return fallbackFps;
	return static_cast<uint16_t>(std::clamp<uint64_t>(1000000 / medianUs, 5, 120));
}

bool CadenceOff(uint32_t encoderFps, uint16_t cadenceFps)
{
	if (encoderFps == 0)
		return false;
	return cadenceFps * 4 > encoderFps * 5 || cadenceFps * 5 < encoderFps * 4; // >25%
}

bool DriftNeedsRecreate(uint32_t encoderFps, uint16_t cadenceFps, uint32_t driftFrames,
	uint64_t sinceRecreateUs)
{
	if (driftFrames < kDriftFrames || sinceRecreateUs < kRecreateCooldownUs)
		return false;
	return CadenceOff(encoderFps, cadenceFps);
}
} // namespace twinpad_cadence

TwinpadClient& TwinpadClient::Instance()
{
	static TwinpadClient client;
	return client;
}

TwinpadClient::TwinpadClient()
{
	m_videoMetrics = std::make_unique<twinpad_video_metrics::TwinpadVideoMetrics>();
	// CR-1a: único punto de contacto con CafeSystem del módulo; inyectado.
	SetTitleRunningPredicate([] { return CafeSystem::IsTitleRunning(); });
}

TwinpadClient::~TwinpadClient()
{
	Stop();
}

// --- Helpers compartidos ------------------------------------------------------

std::string TwinpadClient::Base64Url(const uint8_t* data, size_t size)
{
	return twinpad_base64::Base64Url(data, size);
}

std::vector<uint8_t> TwinpadClient::ScaleRgb(const std::vector<uint8_t>& rgb, uint16_t width,
	uint16_t height, uint16_t targetWidth, uint16_t targetHeight)
{
	return twinpad_yuv::ScaleRgb(rgb, width, height, targetWidth, targetHeight);
}

std::string TwinpadClient::AnnounceLine()
{
	// CR-178: `input_consumption` declara que este adaptador aplica el
	// `input_report` al VPAD; el Servidor deja de espejarlo en el DualSense.
	return std::string("{\"type\":\"game_announce\",\"game_id\":\"") + kGameId
		+ "\",\"game_name\":\"" + kGameName + "\",\"capabilities\":["
		+ kCapabilities + "]}";
}

bool TwinpadClient::SendLine(const std::string& line)
{
	std::scoped_lock lock(m_sdkMutex);
	if (!m_sdk)
		return false;
	return twinpad_client_send_line(m_sdk, line.c_str()) != 0;
}

// --- Lifecycle ----------------------------------------------------------------

bool TwinpadClient::Start(bool captureGamePad)
{
	std::scoped_lock lifecycleLock(m_lifecycleMutex);
	if (m_running.exchange(true))
		return true;
	m_captureGamePad.store(captureGamePad);
	m_lastFrameSentMs.store(0);

	twinpad_client_config config{};
	config.game_id = kGameId;
	config.game_name = kGameName;
	config.capabilities = kCapabilities;
	config.input_consumption = 1;
	config.ipc_port = 0;
	twinpad_client* client = twinpad_client_create(&config);
	if (!client)
	{
		m_running.store(false);
		return false;
	}
	twinpad_client_set_hardware_encoder(client, m_hardwareAccelerationEnabled.load() ? 1 : 0);
	{
		std::scoped_lock lock(m_sdkMutex);
		m_sdk = client;
	}
	if (twinpad_client_start(client) == 0)
	{
		twinpad_client_destroy(client);
		{
			std::scoped_lock lock(m_sdkMutex);
			m_sdk = nullptr;
		}
		m_running.store(false);
		return false;
	}
	m_pollThread = std::thread(&TwinpadClient::PollLoop, this);
	return true;
}

void TwinpadClient::Stop()
{
	{
		std::scoped_lock lifecycleLock(m_lifecycleMutex);
		m_titleActive.store(false);
		m_connectionRequested.store(false);
		m_running.store(false);
	}
	if (m_pollThread.joinable())
		m_pollThread.join();
	twinpad_client* client = nullptr;
	{
		std::scoped_lock lock(m_sdkMutex);
		client = m_sdk;
		m_sdk = nullptr;
	}
	if (client)
	{
		twinpad_client_stop(client);
		twinpad_client_destroy(client);
	}
	m_connected.store(false);
	{
		std::scoped_lock lock(m_frameMutex);
		m_lastFrameRgba.clear();
		m_hasLastFrame = false;
	}
	ResetAmiibo();
}

void TwinpadClient::SetTitleActive(bool active)
{
	m_titleActive.store(active);
	m_connectionRequested.store(active);
	m_captureGamePad.store(active ? true : false);
	if (active)
	{
		if (!m_running.load())
			Start(true);
		return;
	}
	m_connected.store(false);
	ResetAmiibo();
	Stop();
}

void TwinpadClient::RequestConnection()
{
	if (!m_titleActive.load() || !TitleRunning())
		return;
	m_connectionRequested.store(true);
	m_captureGamePad.store(true);
	if (!m_running.load())
		Start(true);
}

void TwinpadClient::CancelConnectionRequest()
{
	SetTitleActive(false);
}

// --- Capture / encoder --------------------------------------------------------

bool TwinpadClient::IsHardwareEncoderActive()
{
	std::scoped_lock lock(m_sdkMutex);
	if (!m_sdk)
		return false;
	return twinpad_client_hardware_encoder_active(m_sdk) != 0;
}

void TwinpadClient::ResetVideoEncoder()
{
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk)
		twinpad_client_request_keyframe(m_sdk);
}

void TwinpadClient::RequestKeyframe()
{
	cemuLog_log(LogType::Force, "[TwinpadVideo] idr_request recibido");
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk)
		twinpad_client_request_keyframe(m_sdk);
}

void TwinpadClient::SetCaptureBitrate(uint32_t bitrateKbps)
{
	bitrateKbps = std::clamp(bitrateKbps, 1000u, 30000u);
	if (m_captureBitrate.exchange(bitrateKbps) == bitrateKbps)
		return;
	RequestKeyframe();
}

void TwinpadClient::SetCaptureResolution(uint32_t width, uint32_t height)
{
	// El encoding I420 exige dimensiones pares; 0/0 desactiva la escala.
	width = (width >> 1) << 1;
	height = (height >> 1) << 1;
	uint64_t resolution = 0;
	if (width != 0 && height != 0)
	{
		width = std::clamp(width, 16u, 3840u);
		height = std::clamp(height, 16u, 2160u);
		resolution = (static_cast<uint64_t>(height) << 32) | width;
	}
	m_captureResolution.exchange(resolution);
}

void TwinpadClient::SetHardwareAccelerationEnabled(bool enabled)
{
	m_hardwareAccelerationEnabled.store(enabled);
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk)
		twinpad_client_set_hardware_encoder(m_sdk, enabled ? 1 : 0);
}

// --- Publishers ---------------------------------------------------------------

void TwinpadClient::PublishGamePadFrame(std::vector<uint8_t>&& pixels, uint16_t width,
	uint16_t height, TwinpadPixelFormat format)
{
	const size_t bytesPerPixel = format == TwinpadPixelFormat::Rgb8
		|| format == TwinpadPixelFormat::Rgb8Srgb ? 3 : 4;
	if (!width || !height || pixels.size() != static_cast<size_t>(width) * height * bytesPerPixel)
		return;
	if (!m_connected.load() || !m_captureGamePad.load())
		return;

	RecordVideoEvent(TwinpadVideoMetricEvent::FRAME_QUEUED);
	const auto convertStarted = std::chrono::steady_clock::now();

	// Normalizar a RGB8 (el SDK espera RGBA; la escala se hace en RGB).
	std::vector<uint8_t> rgb;
	const bool swapBr = format == TwinpadPixelFormat::Bgra8 || format == TwinpadPixelFormat::Bgra8Srgb;
	const bool applySrgb = format == TwinpadPixelFormat::Rgb8Srgb
		|| format == TwinpadPixelFormat::Rgba8Srgb || format == TwinpadPixelFormat::Bgra8Srgb;
	if (bytesPerPixel == 3)
	{
		rgb.resize(pixels.size());
		if (applySrgb)
			std::transform(pixels.begin(), pixels.end(), rgb.begin(), twinpad_yuv::SrgbToRgb);
		else
			rgb = std::move(pixels);
	}
	else
	{
		const size_t pixelCount = static_cast<size_t>(width) * height;
		rgb.resize(pixelCount * 3);
		for (size_t pixel = 0; pixel < pixelCount; ++pixel)
		{
			const size_t source = pixel * 4;
			const size_t destination = pixel * 3;
			for (size_t channel = 0; channel < 3; ++channel)
			{
				const size_t sourceChannel = swapBr && channel == 0 ? 2 : swapBr && channel == 2 ? 0 : channel;
				const uint8_t value = pixels[source + sourceChannel];
				rgb[destination + channel] = applySrgb ? twinpad_yuv::SrgbToRgb(value) : value;
			}
		}
	}

	// CR-030/CR-074/CR-179: la resolución de emisión del GamePad es el marco;
	// el contenido se encuadra con su relación de aspecto.
	const uint64_t targetResolution = m_captureResolution.load(std::memory_order_relaxed);
	const uint32_t targetWidth = static_cast<uint32_t>(targetResolution);
	const uint32_t targetHeight = static_cast<uint32_t>(targetResolution >> 32);
	if (targetWidth > 0 && targetHeight > 0
		&& (targetWidth != static_cast<uint32_t>(width) || targetHeight != static_cast<uint32_t>(height)))
	{
		const auto scaleStarted = std::chrono::steady_clock::now();
		rgb = twinpad_yuv::ScaleRgbPreservingAspect(rgb, width, height,
			static_cast<uint16_t>(targetWidth), static_cast<uint16_t>(targetHeight));
		width = static_cast<uint16_t>(targetWidth);
		height = static_cast<uint16_t>(targetHeight);
		RecordVideoMetric(TwinpadVideoMetricStage::SCALE,
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now() - scaleStarted).count());
	}
	TwinpadCaptureDump(rgb, width, height, format);
	RecordVideoMetric(TwinpadVideoMetricStage::PIXEL_CONVERT,
		std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now() - convertStarted).count());

	std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);
	for (size_t pixel = 0; pixel < static_cast<size_t>(width) * height; ++pixel)
	{
		rgba[pixel * 4] = rgb[pixel * 3];
		rgba[pixel * 4 + 1] = rgb[pixel * 3 + 1];
		rgba[pixel * 4 + 2] = rgb[pixel * 3 + 2];
		rgba[pixel * 4 + 3] = 255;
	}
	{
		std::scoped_lock lock(m_frameMutex);
		m_lastFrameRgba = rgba;
		m_lastFrameWidth = width;
		m_lastFrameHeight = height;
		m_hasLastFrame = true;
		m_lastFramePublished = std::chrono::steady_clock::now();
	}
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk && twinpad_client_publish_frame(m_sdk, rgba.data(), width, height) != 0)
		m_lastFrameSentMs.store(static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count()));
}

void TwinpadClient::PublishAudioBlock(const int16_t* samples, size_t samplesPerChannel,
	uint8_t channels)
{
	if (!samples || samplesPerChannel == 0 || channels == 0 || !m_connected.load())
		return;
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk)
		twinpad_client_publish_audio(m_sdk, samples, samplesPerChannel, channels);
}

void TwinpadClient::PublishRumble(const uint8_t* pattern, uint8_t length)
{
	// CR-184: el SDK serializa `rumble` (base64url y rango 0…120); con longitud
	// 0 el Servidor detiene el motor.
	if (!m_connected.load())
		return;
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk)
		twinpad_client_publish_rumble(m_sdk, pattern, length);
}

// --- Camera / mic / keyboard demands -----------------------------------------

std::string TwinpadClient::CameraRequestLine(bool on)
{
	return on ? "{\"type\":\"camera_request\",\"on\":true}" : "{\"type\":\"camera_request\",\"on\":false}";
}

void TwinpadClient::PublishCameraRequest(bool on)
{
	m_cameraDemandOn.store(on);
	if (!m_connected.load())
		return;
	SendLine(CameraRequestLine(on));
}

std::string TwinpadClient::MicRequestLine(bool on)
{
	return on ? "{\"type\":\"mic_request\",\"on\":true}" : "{\"type\":\"mic_request\",\"on\":false}";
}

void TwinpadClient::PublishMicRequest(bool on)
{
	m_micDemandOn.store(on);
	// CR-183: el SDK publica el `mic_request` y alimenta la cola del teléfono;
	// Cemu solo declara la demanda y consume.
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk)
		twinpad_client_set_mic_demand(m_sdk, on ? 1 : 0);
}

std::string TwinpadClient::KeyboardRequestLine(bool on, const char* textUtf8, unsigned textLength,
	unsigned maxLength)
{
	// CR-184: mismo serializador que usa el SDK para publicar la demanda.
	char buffer[8 * 1024];
	const unsigned long written = twinpad_client_build_keyboard_request_line(on ? 1 : 0,
		textUtf8, textLength, maxLength, buffer, sizeof(buffer));
	return written > 0 ? std::string(buffer, written) : std::string();
}

void TwinpadClient::PublishKeyboardRequest(bool on, const uint16_t* text, uint16_t count,
	uint16_t maxLength)
{
	// CR-044/CR-184: el form del swkbd es UTF-16; el wire lleva el texto completo
	// en UTF-8 (base64url). El SDK lo serializa y lo reenvía al reconectar, así
	// que Cemu solo declara la demanda con el texto vigente.
	m_keyboardDemandOn.store(on);
	std::string utf8;
	if (on)
	{
		const size_t units = text == nullptr ? 0 : count;
		utf8.reserve(units);
		for (size_t i = 0; i < units; ++i)
		{
			const uint32_t c = text[i];
			if (c < 0x80)
				utf8.push_back(static_cast<char>(c));
			else if (c < 0x800)
			{
				utf8.push_back(static_cast<char>(0xC0 | (c >> 6)));
				utf8.push_back(static_cast<char>(0x80 | (c & 0x3F)));
			}
			else
			{
				utf8.push_back(static_cast<char>(0xE0 | (c >> 12)));
				utf8.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
				utf8.push_back(static_cast<char>(0x80 | (c & 0x3F)));
			}
		}
	}
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk)
		twinpad_client_set_keyboard_demand(m_sdk, on ? 1 : 0, utf8.data(),
			static_cast<unsigned>(utf8.size()), maxLength);
}

bool TwinpadClient::ConsumeKeyboardInput(TwinpadKeyboardPending& out)
{
	// CR-184: el SDK valida `keyboard_input`; aquí solo se adapta el texto UTF-8
	// al form UTF-16 del emulador.
	twinpad_client* sdk = nullptr;
	{
		std::scoped_lock lock(m_sdkMutex);
		sdk = m_sdk;
	}
	twinpad_keyboard_input input{};
	if (!sdk || twinpad_client_take_keyboard(sdk, &input) == 0)
		return false;

	switch (input.action)
	{
	case TWINPAD_KEYBOARD_CONFIRM: out.action = TwinpadKeyboardPending::Action::Confirm; break;
	case TWINPAD_KEYBOARD_CANCEL: out.action = TwinpadKeyboardPending::Action::Cancel; break;
	default: out.action = TwinpadKeyboardPending::Action::Update; break;
	}
	out.text.clear();
	if (out.action != TwinpadKeyboardPending::Action::Update)
		return true;

	// UTF-8 válido (lo garantizó el SDK), sin sobrelargos.
	const auto* bytes = input.text;
	const size_t size = strnlen(reinterpret_cast<const char*>(bytes), sizeof(input.text));
	out.text.reserve(size);
	for (size_t i = 0; i < size;)
	{
		const uint8_t b0 = bytes[i];
		if (b0 < 0x80)
		{
			out.text.push_back(b0);
			i += 1;
		}
		else if ((b0 & 0xE0) == 0xC0 && i + 1 < size)
		{
			out.text.push_back(static_cast<uint16_t>(
				((b0 & 0x1F) << 6) | (bytes[i + 1] & 0x3F)));
			i += 2;
		}
		else if ((b0 & 0xF0) == 0xE0 && i + 2 < size)
		{
			out.text.push_back(static_cast<uint16_t>(
				((b0 & 0x0F) << 12) | ((bytes[i + 1] & 0x3F) << 6) | (bytes[i + 2] & 0x3F)));
			i += 3;
		}
		else
		{
			return false;
		}
	}
	return true;
}

bool TwinpadClient::ConsumeMicSamples(int16_t* dst, size_t count)
{
	if (!dst || count == 0)
		return false;
	std::scoped_lock lock(m_sdkMutex);
	if (!m_sdk || twinpad_client_mic_pending(m_sdk) < kMicCushionSamples)
		return false;
	// Sin colchón suficiente el SDK rellena silencio; por eso se comprueba
	// antes el pendiente y el HLE mantiene su fuente local cuando no hay audio.
	return twinpad_client_read_mic(m_sdk, dst, static_cast<unsigned>(count), kMicSampleRate)
		== count;
}

// --- Estado de input (VPAD/gyro monitor) -------------------------------------

TwinpadInputState TwinpadClient::GetInputState() const
{
	return GetInputState(1);
}

TwinpadInputState TwinpadClient::GetInputState(uint8_t player) const
{
	std::scoped_lock lock(m_inputMutex);
	if (player < 1 || player > m_inputStates.size())
		return TwinpadInputState{};
	return m_inputStates[player - 1];
}

TwinpadInputState TwinpadClient::GetGyroMonitorState() const
{
	std::scoped_lock lock(m_inputMutex);
	return m_hasGyroMonitorState ? m_gyroMonitorState : TwinpadInputState{};
}

bool TwinpadClient::HasFreshMotionInput() const
{
	std::scoped_lock lock(m_inputMutex);
	return m_hasFreshMotionInput
		&& std::chrono::steady_clock::now() - m_lastMotionReceived <= std::chrono::milliseconds(200);
}

TwinpadFusedMotionState TwinpadClient::GetFusedMotionState() const
{
	std::scoped_lock lock(m_inputMutex);
	return m_fusedMotionState;
}

void TwinpadClient::SetFusedMotionState(const TwinpadFusedMotionState& state)
{
	std::scoped_lock lock(m_inputMutex);
	m_fusedMotionState = state;
}

std::vector<TwinpadMotionSample> TwinpadClient::DrainPendingMotionSamples()
{
	std::vector<TwinpadMotionSample> pending;
	{
		std::scoped_lock lock(m_inputMutex);
		pending.swap(m_pendingMotionSamples);
	}
	return pending;
}

std::vector<TwinpadMotionSample> TwinpadClient::DrainPendingMotionSamples(uint8_t player)
{
	std::vector<TwinpadMotionSample> pending;
	{
		std::scoped_lock lock(m_inputMutex);
		auto& queue = m_pendingMotionSamples;
		for (auto it = queue.begin(); it != queue.end();)
		{
			if (it->player == player)
			{
				pending.push_back(*it);
				it = queue.erase(it);
			}
			else
				++it;
		}
	}
	return pending;
}

// --- Métricas de video (CR-053) ----------------------------------------------

void TwinpadClient::RecordVideoMetric(TwinpadVideoMetricStage stage, uint64_t elapsedNanoseconds)
{
	m_videoMetrics->RecordStage(stage, elapsedNanoseconds);
}

void TwinpadClient::RecordVideoEvent(TwinpadVideoMetricEvent event)
{
	m_videoMetrics->RecordEvent(event);
}

// --- Sondeo del SDK -----------------------------------------------------------

void TwinpadClient::ApplyInputSnapshot(const twinpad_input& input)
{
	if (input.player < 1 || input.player > m_inputStates.size())
		return;
	const size_t playerIndex = input.player - 1;
	std::scoped_lock lock(m_inputMutex);
	if (m_hasInputSeq[playerIndex] && input.seq <= m_inputStates[playerIndex].seq)
		return;

	TwinpadInputState state{};
	state.player = static_cast<uint8_t>(input.player);
	state.seq = input.seq;
	state.stickLx = static_cast<int8_t>(input.stick_lx);
	state.stickLy = static_cast<int8_t>(input.stick_ly);
	state.stickRx = static_cast<int8_t>(input.stick_rx);
	state.stickRy = static_cast<int8_t>(input.stick_ry);
	state.dpad = static_cast<uint8_t>(input.dpad);
	state.buttons = static_cast<uint16_t>(input.buttons);
	state.triggerL2 = static_cast<uint8_t>(input.trigger_l2);
	state.triggerR2 = static_cast<uint8_t>(input.trigger_r2);
	state.touchX = static_cast<uint16_t>(input.touch_x);
	state.touchY = static_cast<uint16_t>(input.touch_y);
	state.touchPressed = input.touch_pressed != 0;
	state.motionValid = input.has_motion != 0;
	state.motionTimestampUs = input.motion_timestamp_us;
	state.accel = {input.accel[0], input.accel[1], input.accel[2]};
	state.gyro = {input.gyro[0], input.gyro[1], input.gyro[2]};

	m_inputStates[playerIndex] = state;
	m_hasInputSeq[playerIndex] = true;
	if (input.player == 1)
	{
		m_gyroMonitorState = state;
		m_hasGyroMonitorState = state.motionValid;
	}

	if (state.motionValid)
	{
		// CR-045: cada muestra con motion válido se encola para el drenaje por
		// frame del VPAD; drop-old al llenar la cola.
		TwinpadMotionSample pending{};
		pending.player = state.player;
		pending.timestampUs = state.motionTimestampUs;
		pending.seq = state.seq;
		pending.accel = state.accel;
		pending.gyro = state.gyro;
		m_pendingMotionSamples.push_back(std::move(pending));
		if (m_pendingMotionSamples.size() > kMotionQueueMaxSamples)
			m_pendingMotionSamples.erase(m_pendingMotionSamples.begin());

		if (!m_hasMotionTimestamp || state.motionTimestampUs > m_lastMotionTimestampUs)
		{
			m_lastMotionTimestampUs = state.motionTimestampUs;
			m_hasMotionTimestamp = true;
			m_lastMotionReceived = std::chrono::steady_clock::now();
			m_hasFreshMotionInput = true;
		}
		if (state.seq % kGyroLogReportInterval == 0)
			cemuLog_log(LogType::Force,
				"[TwinpadGyro] stage=cemu_rx seq={} timestamp_us={} accel=({:.5f},{:.5f},{:.5f}) gyro=({:.5f},{:.5f},{:.5f})",
				state.seq, state.motionTimestampUs,
				state.accel[0], state.accel[1], state.accel[2],
				state.gyro[0], state.gyro[1], state.gyro[2]);
	}
	else
	{
		m_hasFreshMotionInput = false;
		m_hasMotionTimestamp = false;
		m_lastMotionTimestampUs = 0;
		m_lastMotionReceived = {};
		m_fusedMotionState = TwinpadFusedMotionState{};
	}
}

void TwinpadClient::DispatchLine(const std::string& line)
{
	const std::string type = LineType(line);
	if (type.empty())
		return;
	// CR-034: camera_frame H.264 320x240 del teléfono; se decodifica aquí.
	if (type == "camera_frame")
		TwinpadCameraDecoder::Instance().DecodeLine(line);
	// CR-035/CR-183: el `mic_chunk` lo consume el SDK (cola 32 kHz); el host
	// solo lee con `read_mic`, así que aquí no se parsea.
	// CR-044/CR-126/CR-184: `keyboard_input` y `amiibo_tag` los consume el SDK
	// (colas propias); el host los recoge por `take_keyboard`/`take_nfc`.
}

void TwinpadClient::ResendDemandsAfterConnect()
{
	// CR-184: el SDK reenvía solo la demanda de teclado y de micrófono; aquí
	// queda la cámara, que el host sigue publicando.
	if (m_cameraDemandOn.load())
		SendLine(CameraRequestLine(true));
}

void TwinpadClient::PublishPendingRepeat()
{
	// CR-036: sin frame nuevo en el intervalo, se reenvía el último ya escalado
	// para que el stream no se congele.
	if (!m_connected.load() || !m_captureGamePad.load())
		return;
	std::vector<uint8_t> frame;
	uint16_t width = 0;
	uint16_t height = 0;
	{
		std::scoped_lock lock(m_frameMutex);
		if (!m_hasLastFrame
			|| std::chrono::steady_clock::now() - m_lastFramePublished
				< std::chrono::milliseconds(kFrameRepeatIntervalMs))
			return;
		frame = m_lastFrameRgba;
		width = m_lastFrameWidth;
		height = m_lastFrameHeight;
		m_lastFramePublished = std::chrono::steady_clock::now();
	}
	std::scoped_lock lock(m_sdkMutex);
	if (m_sdk && twinpad_client_publish_frame(m_sdk, frame.data(), width, height) != 0)
		m_lastFrameSentMs.store(static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count()));
}

void TwinpadClient::PollLoop()
{
	while (m_running.load())
	{
		if (!m_titleActive.load() || !m_connectionRequested.load() || !TitleRunning())
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			continue;
		}

		twinpad_client* sdk = nullptr;
		{
			std::scoped_lock lock(m_sdkMutex);
			sdk = m_sdk;
		}
		if (!sdk)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			continue;
		}

		const bool connected = twinpad_client_connected(sdk) != 0;
		if (connected != m_connected.load())
		{
			m_connected.store(connected);
			if (connected)
			{
				ResendDemandsAfterConnect();
				std::scoped_lock lock(m_frameMutex);
				m_lastFramePublished = std::chrono::steady_clock::now();
			}
			else
			{
				ResetAmiibo();
				m_hasFreshMotionInput = false;
			}
		}
		// CR-184: lecturas NFC que validó el SDK, al HLE `nn::nfp`.
		twinpad_nfc_tag tag{};
		while (connected && twinpad_client_take_nfc(sdk, &tag) != 0)
			ApplyAmiiboTag(tag);
		if (connected)
			RefreshAmiiboPresence();

		for (unsigned player = 1; player <= 2; ++player)
		{
			twinpad_input input{};
			input.dpad = TWINPAD_DPAD_NEUTRAL;
			if (twinpad_client_take_input(sdk, player, &input) != 0)
				ApplyInputSnapshot(input);
		}

		char lineBuffer[64 * 1024];
		while (twinpad_client_take_line(sdk, lineBuffer, sizeof(lineBuffer)) > 0)
			DispatchLine(lineBuffer);

		PublishPendingRepeat();

		// CR-053/CR-147: log de la ventana y línea del HUD (~1 s).
		twinpad_video_metrics::FlushResult result;
		const bool windowClosed = m_videoMetrics->FlushIfDue(result);
		if (windowClosed)
		{
			cemuLog_log(LogType::Force, "{}", result.summary);
			m_hudStagesJson = result.stagesJson;
			m_hudEventsJson = result.eventsJson;
		}
		const uint64_t nowMs = twinpad_video_metrics::NowMs();
		if (windowClosed || twinpad_video_metrics::HudRefreshDue(nowMs, m_lastHudSentMs))
		{
			m_lastHudSentMs = nowMs;
			const std::string statsLine = twinpad_video_metrics::BuildStatsLine(
				twinpad_video_metrics::kReportIntervalMs, IsHardwareEncoderActive(),
				m_lastFrameWidth, m_lastFrameHeight, m_lastFrameWidth, m_lastFrameHeight,
				m_hudStagesJson, m_hudEventsJson);
			SendLine(statsLine);
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
}
