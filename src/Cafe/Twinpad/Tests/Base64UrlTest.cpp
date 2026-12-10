#include "Common/precompiled.h"
#include "Cafe/Twinpad/Client/TwinpadClient.h"
#include "Cafe/Twinpad/Channels/TwinpadKeyboardChannel.h"
#include "Cafe/Twinpad/Core/TwinpadVideoMetrics.h"
#include "Cafe/Twinpad/Video/TwinpadCameraDecoder.h"
#include "Cafe/Twinpad/Video/TwinpadYuvConvert.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"

#include <initializer_list>

namespace
{
std::string Base64UrlReference(const uint8_t* data, size_t size)
{
	static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
	std::string encoded;
	for (size_t index = 0; index < size; index += 3)
	{
		const uint32_t block = (static_cast<uint32_t>(data[index]) << 16)
			| (index + 1 < size ? static_cast<uint32_t>(data[index + 1]) << 8 : 0)
			| (index + 2 < size ? static_cast<uint32_t>(data[index + 2]) : 0);
		encoded.push_back(alphabet[(block >> 18) & 63]);
		encoded.push_back(alphabet[(block >> 12) & 63]);
		if (index + 1 < size)
			encoded.push_back(alphabet[(block >> 6) & 63]);
		if (index + 2 < size)
			encoded.push_back(alphabet[block & 63]);
	}
	return encoded;
}
}

void VulkanRenderer_twinpad_readback_test()
{
	// TEST-075 — verifies SPEC-003: completed Twinpad readbacks are chosen newest-first without waiting.
	using Slot = VulkanRenderer::TwinpadReadbackSlot;
	std::array<Slot, VulkanRenderer::TWINPAD_READBACK_SLOT_COUNT> slots{};
	slots[0].pending = true;
	slots[0].sequence = 8;
	slots[0].commandBufferId = 10;
	slots[1].pending = true;
	slots[1].sequence = 9;
	slots[1].commandBufferId = 12;
	slots[2].pending = true;
	slots[2].sequence = 7;
	slots[2].commandBufferId = 9;
	cemu_assert_debug(VulkanRenderer::FindNewestCompletedTwinpadReadbackSlot(slots, 11) == 0);
	cemu_assert_debug(VulkanRenderer::FindNewestCompletedTwinpadReadbackSlot(slots, 13) == 1);
	cemu_assert_debug(VulkanRenderer::FindNewestCompletedTwinpadReadbackSlot(slots, 9) == slots.size());
	slots[1].pending = false;
	slots[2].pending = false;
	cemu_assert_debug(VulkanRenderer::FindNewestCompletedTwinpadReadbackSlot(slots, 13) == 0);

	// A partially allocated ring may have no completed slot while every
	// allocated slot is pending; callers must compare against slots.size().
	slots[0].pending = true;
	slots[0].commandBufferId = 13;
	slots[1].pending = true;
	slots[1].commandBufferId = 14;
	const size_t noCompletedSlot = VulkanRenderer::FindOldestCompletedTwinpadReadbackSlot(slots, 13);
	cemu_assert_debug(noCompletedSlot == slots.size());
	cemu_assert_debug(noCompletedSlot != 2);
}



void TwinpadClient_base64url_test()
{
	const auto encode = [](std::initializer_list<uint8_t> bytes) {
		return TwinpadClient::Base64Url(bytes.begin(), bytes.size());
	};
	cemu_assert_debug(encode({}) == "");
	cemu_assert_debug(encode({0x66}) == "Zg");
	cemu_assert_debug(encode({0x66, 0x6f}) == "Zm8");
	cemu_assert_debug(encode({0x66, 0x6f, 0x6f}) == "Zm9v");
	cemu_assert_debug(encode({0xfb, 0xff}) == "-_8");

	std::vector<uint8_t> frame(1280 * 720 * 3);
	for (size_t index = 0; index < frame.size(); ++index)
		frame[index] = static_cast<uint8_t>((index * 37 + index / 19) % 256);
	const auto encoded = TwinpadClient::Base64Url(frame.data(), frame.size());
	cemu_assert_debug(encoded == Base64UrlReference(frame.data(), frame.size()));
	cemu_assert_debug(encoded.size() == (frame.size() * 4 + 2) / 3);
	cemu_assert_debug(encoded.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == std::string::npos);
}

namespace
{
struct H264ParameterSets
{
	bool sps{};
	bool pps{};
	bool idr{};
	bool contractCompliant{};
};

H264ParameterSets InspectAnnexB(const std::vector<uint8_t>& bytes)
{
	H264ParameterSets result;
	auto findStartCode = [&bytes](size_t from, size_t& prefixSize) {
		for (size_t index = from; index + 3 <= bytes.size(); ++index)
		{
			if (bytes[index] != 0 || bytes[index + 1] != 0)
				continue;
			if (bytes[index + 2] == 1)
			{
				prefixSize = 3;
				return index;
			}
			if (index + 4 <= bytes.size() && bytes[index + 2] == 0 && bytes[index + 3] == 1)
			{
				prefixSize = 4;
				return index;
			}
		}
		return bytes.size();
	};

	size_t prefixSize = 0;
	size_t start = findStartCode(0, prefixSize);
	while (start < bytes.size())
	{
		const size_t nal = start + prefixSize;
		size_t nextPrefixSize = 0;
		const size_t next = findStartCode(nal + 1, nextPrefixSize);
		if (nal < bytes.size())
		{
			const uint8_t type = bytes[nal] & 0x1f;
			result.sps |= type == 7;
			result.pps |= type == 8;
			result.idr |= type == 5;
			if (type == 7 && nal + 3 < bytes.size())
			{
				const uint8_t profileIdc = bytes[nal + 1];
				const uint8_t constraints = bytes[nal + 2];
				const uint8_t levelIdc = bytes[nal + 3];
				// CR-041: contrato del stream relajado — Baseline (66) o Main (77), nivel ≤4.2.
				result.contractCompliant |= (profileIdc == 66 || profileIdc == 77) && levelIdc != 0 && levelIdc <= 42;
			}
		}
		start = next;
		prefixSize = nextPrefixSize;
	}
	return result;
}
}

void TwinpadClient_hud_line_test(); // CR-147 (TEST-0258)

void TwinpadClient_h264_encoder_test()
{
	// TEST-073 — verifies SPEC-003/006: real OpenH264 access units carry Annex B SPS/PPS and IDR metadata.
	auto& client = TwinpadClient::Instance();
	client.SetHardwareAccelerationEnabled(false);
	client.ResetVideoEncoder();
	cemu_assert_debug(!client.IsHardwareAccelerationEnabled());
	std::vector<uint8_t> frame(64 * 64 * 3);
	for (size_t index = 0; index < frame.size(); ++index)
		frame[index] = static_cast<uint8_t>((index * 37 + index / 19) % 256);

	TwinpadEncodedFrame first;
	const bool firstEncoded = client.EncodeGamePadFrame(frame, 64, 64, first);
	cemu_assert_debug(firstEncoded);
	if (firstEncoded)
	{
		const auto nals = InspectAnnexB(first.annexB);
		cemu_assert_debug(first.idr);
		cemu_assert_debug(nals.idr);
		cemu_assert_debug(nals.sps);
		cemu_assert_debug(nals.pps);
		cemu_assert_debug(nals.contractCompliant);
	}
	cemu_assert_debug(!client.IsHardwareEncoderActive());
	std::this_thread::sleep_for(std::chrono::milliseconds(1));
	TwinpadEncodedFrame second;
	const bool secondEncoded = client.EncodeGamePadFrame(frame, 64, 64, second);
	cemu_assert_debug(secondEncoded);
	if (secondEncoded)
		cemu_assert_debug(second.timestampUs > first.timestampUs);

	client.ResetVideoEncoder();
	TwinpadEncodedFrame afterReset;
	const bool resetEncoded = client.EncodeGamePadFrame(frame, 64, 64, afterReset);
	cemu_assert_debug(resetEncoded);
	if (resetEncoded)
	{
		const auto nals = InspectAnnexB(afterReset.annexB);
		cemu_assert_debug(afterReset.idr);
		cemu_assert_debug(nals.idr);
		cemu_assert_debug(nals.sps);
		cemu_assert_debug(nals.pps);
		cemu_assert_debug(nals.contractCompliant);
	}

	client.ResetVideoEncoder();
	client.SetHardwareAccelerationEnabled(false);
}

void TwinpadClient_hardware_encoder_test()
{
	// TEST-082 — verifies CR-020: hardware encoding is opt-in and uses the same H.264 contract when available.
	auto& client = TwinpadClient::Instance();
	client.SetHardwareAccelerationEnabled(false);
	client.ResetVideoEncoder();
	cemu_assert_debug(!client.IsHardwareAccelerationEnabled());

	std::vector<uint8_t> frame(64 * 64 * 3, 128);
	TwinpadEncodedFrame software;
	const bool softwareEncoded = client.EncodeGamePadFrame(frame, 64, 64, software);
	cemu_assert_debug(softwareEncoded);
	if (!softwareEncoded)
	{
		client.ResetVideoEncoder();
		return;
	}
	cemu_assert_debug(!client.IsHardwareEncoderActive());

	client.SetHardwareAccelerationEnabled(true);
	cemu_assert_debug(client.IsHardwareAccelerationEnabled());
	TwinpadEncodedFrame accelerated;
	const bool acceleratedEncoded = client.EncodeGamePadFrame(frame, 64, 64, accelerated);
	cemu_assert_debug(acceleratedEncoded);
	if (acceleratedEncoded)
	{
		const auto nals = InspectAnnexB(accelerated.annexB);
		cemu_assert_debug(accelerated.idr);
		cemu_assert_debug(nals.idr);
		cemu_assert_debug(nals.sps);
		cemu_assert_debug(nals.pps);
		cemu_assert_debug(nals.contractCompliant);
	}

	client.SetHardwareAccelerationEnabled(false);
	TwinpadEncodedFrame disabled;
	const bool disabledEncoded = client.EncodeGamePadFrame(frame, 64, 64, disabled);
	cemu_assert_debug(disabledEncoded);
	cemu_assert_debug(!client.IsHardwareEncoderActive());
	client.ResetVideoEncoder();
}

// TEST-0258 — verifies SPEC-002 R26 / DES-004 §7.5 (CR-147): la linea
// `video_stage_stats` del HUD se compone en un solo lugar con los detalles
// vivos y las etapas de la ultima ventana cerrada, y los detalles se reenvian
// cada <=1 s en vez de esperar la ventana de 5 s del log.
void TwinpadClient_hud_line_test()
{
	using namespace twinpad_video_metrics;
	cemu_assert_debug(HudRefreshDue(1000, 0)); // primer envio de la sesion
	cemu_assert_debug(!HudRefreshDue(1999, 1000));
	cemu_assert_debug(HudRefreshDue(2000, 1000));
	cemu_assert_debug(!HudRefreshDue(999, 1000)); // reloj no monotono: no dispara

	const std::string stages =
		"{\"stage\":\"hardware_encoder\",\"count\":60,\"avg_us\":900,\"max_us\":1500}";
	cemu_assert_debug(BuildStatsLine(kReportIntervalMs, true, 854, 480, 1280, 720, stages, "")
		== "{\"type\":\"video_stage_stats\",\"window_ms\":5000,\"hw\":true,\"in_w\":854,"
		   "\"in_h\":480,\"out_w\":1280,\"out_h\":720,\"stages\":[{\"stage\":"
		   "\"hardware_encoder\",\"count\":60,\"avg_us\":900,\"max_us\":1500}],"
		   "\"events\":[]}");
	// Sin backend hardware ni fuente de video (Plugin sin datos todavia): la
	// linea sigue siendo valida para el peor caso, con arreglos vacios.
	cemu_assert_debug(BuildStatsLine(kReportIntervalMs, false, 0, 0, 0, 0, "", "")
		== "{\"type\":\"video_stage_stats\",\"window_ms\":5000,\"hw\":false,\"in_w\":0,"
		   "\"in_h\":0,\"out_w\":0,\"out_h\":0,\"stages\":[],\"events\":[]}");
}

// TEST-096 — verifies SPEC-006 (CR-034): camera_frame is accepted only as 320x240 with
// valid base64url H.264 data, the decoder reports no frame until one decodes, and a
// decoded 4:2:0 frame lands in the CAM surface as NV12 (full Y plane + interleaved UV).
void TwinpadCameraDecoder_camera_frame_test()
{
	auto& decoder = TwinpadCameraDecoder::Instance();
	cemu_assert_debug(!decoder.HasFrame());
	cemu_assert_debug(!decoder.DecodeLine(R"({"type":"camera_frame","w":640,"h":480,"ts_capture_us":0,"idr":true,"data":"AAEC"})"));
	cemu_assert_debug(!decoder.DecodeLine(R"({"type":"camera_frame","w":320,"h":240,"ts_capture_us":0,"idr":true,"data":"!!"})"));
	cemu_assert_debug(!decoder.DecodeLine(R"({"type":"camera_frame","w":320,"h":240,"ts_capture_us":0,"idr":true,"data":"AAEC"})"));
	cemu_assert_debug(!decoder.DecodeLine(R"({"type":"rumble"})"));
	cemu_assert_debug(!decoder.HasFrame());
	uint8_t out[16];
	cemu_assert_debug(decoder.CopyLatestNv12(out, sizeof(out)) == 0);

	// 4x2 con stride mayor que el ancho (alineación 16) para probar el muestreo.
	uint8_t luma[2 * 16];
	uint8_t chromaU[1 * 16];
	uint8_t chromaV[1 * 16];
	for (int row = 0; row < 2; ++row)
		for (int column = 0; column < 16; ++column)
			luma[row * 16 + column] = static_cast<uint8_t>(row * 16 + column);
	for (int column = 0; column < 16; ++column)
	{
		chromaU[column] = static_cast<uint8_t>(100 + column);
		chromaV[column] = static_cast<uint8_t>(200 + column);
	}

	std::vector<uint8_t> nv12;
	cemu_assert_debug(TwinpadCameraDecoder::ConvertToNv12(
		luma, 16, chromaU, chromaV, 16, 4, 2, nv12));
	cemu_assert_debug(nv12.size() == 4 * 2 + 4 * 2 / 2);
	cemu_assert_debug(nv12.size() == 12);
	if (nv12.size() == 12)
	{
		// Y completo, fila a fila, sin el relleno del stride.
		cemu_assert_debug(nv12[0] == 0 && nv12[3] == 3);
		cemu_assert_debug(nv12[4] == 16 && nv12[7] == 19);
		// UV intercalado: dos pares por fila de croma.
		cemu_assert_debug(nv12[8] == 100 && nv12[9] == 200);
		cemu_assert_debug(nv12[10] == 101 && nv12[11] == 201);
	}

	// Geometría impar o puntero nulo: no produce buffer.
	std::vector<uint8_t> rejected;
	cemu_assert_debug(!TwinpadCameraDecoder::ConvertToNv12(
		luma, 16, chromaU, chromaV, 16, 3, 2, rejected));
	cemu_assert_debug(!TwinpadCameraDecoder::ConvertToNv12(
		nullptr, 16, chromaU, chromaV, 16, 4, 2, rejected));
	cemu_assert_debug(rejected.empty());
}// TEST-0100 — verifies SPEC-006 (CR-038): the camera demand has exactly two canonical
// wire lines and is remembered safely while the IPC channel is offline (it will be
// re-sent by ConnectPrimary after game_announce).
void TwinpadClient_camera_request_test()
{
	cemu_assert_debug(TwinpadClient::CameraRequestLine(true)
		== R"({"type":"camera_request","on":true})");
	cemu_assert_debug(TwinpadClient::CameraRequestLine(false)
		== R"({"type":"camera_request","on":false})");

	// Sin conexión, recordar la demanda no debe crashear ni corromper estado.
	TwinpadClient::Instance().PublishCameraRequest(true);
	cemu_assert_debug(TwinpadClient::Instance().m_cameraDemandOn.load() == true);
	TwinpadClient::Instance().PublishCameraRequest(false);
	cemu_assert_debug(TwinpadClient::Instance().m_cameraDemandOn.load() == false);
}

// TEST-0290 (CR-179): la resolución de `video_config` es un marco de calidad;
// el contenido se encuadra con su relación de aspecto y barras negras, y el
// frame codificado mide exactamente el marco pedido.
void TwinpadYuv_fit_test()
{
	// 4:3 dentro de 16:9 -> pillarbox 1440x1080 centrado.
	const auto pillar = twinpad_yuv::FitPreservingAspect(256, 192, 1920, 1080);
	cemu_assert_debug(pillar.width == 1440 && pillar.height == 1080);
	cemu_assert_debug(pillar.x == 240 && pillar.y == 0);
	// 2:3 (DS apilado) dentro de 16:9 -> conserva la forma.
	const auto tall = twinpad_yuv::FitPreservingAspect(256, 384, 1920, 1080);
	cemu_assert_debug(tall.width == 720 && tall.height == 1080 && tall.x == 600);
	// 21:9 dentro de 16:9 -> letterbox con bandas.
	const auto wide = twinpad_yuv::FitPreservingAspect(2560, 1080, 1920, 1080);
	cemu_assert_debug(wide.width == 1920 && wide.height == 810 && wide.y == 135);
	// 4x2 rojo dentro de un marco 4x4: contenido en la fila 1, barras negras.
	std::vector<uint8_t> source(4 * 2 * 3, 0);
	for (size_t pixel = 0; pixel < 8; ++pixel)
		source[pixel * 3] = 255;
	const auto frame = twinpad_yuv::ScaleRgbPreservingAspect(source, 4, 2, 4, 4);
	cemu_assert_debug(frame.size() == 4 * 4 * 3);
	cemu_assert_debug(frame[0] == 0 && frame[1] == 0 && frame[2] == 0);
	cemu_assert_debug(frame[(1 * 4 + 0) * 3] == 255);
	cemu_assert_debug(frame[(3 * 4 + 0) * 3] == 0);
	// Marco igual a la fuente: se devuelve la entrada intacta (nativa).
	cemu_assert_debug(twinpad_yuv::ScaleRgbPreservingAspect(source, 4, 2, 4, 2) == source);
}

// TEST-0289 — verifies SPEC-006 §7 (CR-178): el anuncio de Cemu declara
// `input_consumption` —su adaptador aplica el `input_report` al VPAD— para que
// el Servidor no lo espeje en el DualSense virtual (SPEC-004 §8.4, CR-177), y
// sigue siendo una única línea NDJSON con su `game_id` y las demás
// capabilities.
void TwinpadClient_announce_test()
{
	const std::string announce = TwinpadClient::AnnounceLine();
	cemu_assert_debug(announce == R"announce({"type":"game_announce","game_id":"cemu","game_name":"Cemu (experimental)","capabilities":["second_screen","audio","input_consumption"]})announce");
	cemu_assert_debug(announce.find('\n') == std::string::npos);
}

// TEST-0103 — verifies SPEC-006 (CR-035): the microphone demand has exactly two
// canonical wire lines, wire `mic_chunk` is strictly validated (sample/byte
// coherence), it enqueues FIFO as host-order s16 and a warm queue feeds
// ConsumeMicSamples only under fresh demand.
void TwinpadClient_mic_test()
{
	cemu_assert_debug(TwinpadClient::MicRequestLine(true)
		== R"({"type":"mic_request","on":true})");
	cemu_assert_debug(TwinpadClient::MicRequestLine(false)
		== R"({"type":"mic_request","on":false})");

	// Sin conexión, recordar la demanda no debe crashear ni corromper estado.
	TwinpadClient::Instance().PublishMicRequest(true);
	cemu_assert_debug(TwinpadClient::Instance().m_micDemandOn.load() == true);
	TwinpadClient::Instance().PublishMicRequest(false);
	cemu_assert_debug(TwinpadClient::Instance().m_micDemandOn.load() == false);

	auto& client = TwinpadClient::Instance();
	// Chunk canónico: 32 muestras (1 ms @ 32 kHz); muestras 0x0001 y 0xFFFF en s16le.
	std::vector<uint8_t> pcm(64, 0);
	pcm[0] = 0x01; pcm[1] = 0x00; pcm[2] = 0xFF; pcm[3] = 0xFF;
	const std::string encoded = TwinpadClient::Base64Url(pcm.data(), pcm.size());
	const std::string chunkLine
		= "{\"type\":\"mic_chunk\",\"samples\":32,\"data\":\"" + encoded + "\"}";
	cemu_assert_debug(client.FeedMicChunk(chunkLine));

	// Coherencia: bytes que no corresponden a `samples` o muestras fuera
	// de rango se ignoran (E4 del CR-035).
	const std::string badCount = "{\"type\":\"mic_chunk\",\"samples\":33,\"data\":\"" + encoded + "\"}";
	cemu_assert_debug(!client.FeedMicChunk(badCount));
	const std::string badType = "{\"type\":\"mic_chunk\",\"samples\":32,\"data\":\"!!\"}";
	cemu_assert_debug(!client.FeedMicChunk(badType));
	const std::string badMin = "{\"type\":\"mic_chunk\",\"samples\":31,\"data\":\"AAAA\"}";
	cemu_assert_debug(!client.FeedMicChunk(badMin));

	// Demanda vigente + cola fresca → s16 host-order FIFO y consumo completo.
	client.PublishMicRequest(true);
	int16_t sink[32] = {};
	cemu_assert_debug(client.ConsumeMicSamples(sink, 32));
	cemu_assert_debug(sink[0] == 1 && sink[1] == -1 && sink[2] == 0);
	// La cola ya está vacía: sin datos suficientes no se consumen parciales.
	cemu_assert_debug(!client.ConsumeMicSamples(sink, 32));
	client.PublishMicRequest(false);
}


void TwinpadClient_drc_scale_test()
{
	// TEST-088/TEST-0150 — verifies SPEC-003/CR-030/CR-074: the GamePad (DRC)
	// emission resolution is applied by nearest-neighbor scaling before the
	// encoder, in both directions (upscale allowed), and 0/0 stays native.
	auto& client = TwinpadClient::Instance();
	std::vector<uint8_t> source(2 * 2 * 3);
	// Cuadrantes: izquierda azul, derecha roja (verificables por canal).
	source[0] = 0; source[1] = 0; source[2] = 255; // píxel (0,0)
	source[3] = 255; source[4] = 0; source[5] = 0; // píxel (1,0)
	source[6] = 0; source[7] = 0; source[8] = 255; // píxel (0,1)
	source[9] = 255; source[10] = 0; source[11] = 0; // píxel (1,1)

	// Escala 2×2 → 2×2: identidad (target igual, sin copia).
	const auto identity = TwinpadClient::ScaleRgb(source, 2, 2, 2, 2);
	cemu_assert_debug(identity.size() == source.size());
	cemu_assert_debug(identity == source);

	// Escala 2×2 → 1×1: nearest muestrea el píxel superior izquierdo.
	const auto shrunk = TwinpadClient::ScaleRgb(source, 2, 2, 1, 1);
	cemu_assert_debug(shrunk.size() == 3);
	if (shrunk.size() == 3)
	{
		cemu_assert_debug(shrunk[0] == 0);
		cemu_assert_debug(shrunk[1] == 0);
		cemu_assert_debug(shrunk[2] == 255);
	}

	// CR-074: upscale 2×2 → 4×4 (nearest muestrea la esquina de cada
	// bloque 2×2; mismo mecanismo que la reducción).
	const auto upscaled = TwinpadClient::ScaleRgb(source, 2, 2, 4, 4);
	cemu_assert_debug(upscaled.size() == 4 * 4 * 3);
	if (upscaled.size() == 4 * 4 * 3)
	{
		cemu_assert_debug(upscaled[0] == 0 && upscaled[1] == 0 && upscaled[2] == 255); // (0,0) azul
		cemu_assert_debug(upscaled[(2 * 4 + 2) * 3] == 255
			&& upscaled[(2 * 4 + 2) * 3 + 1] == 0
			&& upscaled[(2 * 4 + 2) * 3 + 2] == 0); // (2,2) rojo
	}

	// Entrada inválida: buffer que no corresponde a w×h×3 → vacío.
	cemu_assert_debug(TwinpadClient::ScaleRgb(source, 4, 4, 2, 2).empty());
	cemu_assert_debug(TwinpadClient::ScaleRgb(source, 2, 2, 0, 2).empty());

	// SetCaptureResolution: target impar baja al par inferior; las transiciones
	// de 720p/1080p/nativo cambian como pares completos, sin dimensión obsoleta.
	client.SetCaptureResolution(1280, 720);
	cemu_assert_debug(client.GetCaptureRequestWidth() == 1280);
	cemu_assert_debug(client.GetCaptureRequestHeight() == 720);
	client.SetCaptureResolution(1920, 1080);
	cemu_assert_debug(client.GetCaptureRequestWidth() == 1920);
	cemu_assert_debug(client.GetCaptureRequestHeight() == 1080);
	client.SetCaptureResolution(1919, 1079);
	cemu_assert_debug(client.GetCaptureRequestWidth() == 1918);
	cemu_assert_debug(client.GetCaptureRequestHeight() == 1078);
	client.SetCaptureResolution(0, 0);
	cemu_assert_debug(client.GetCaptureRequestWidth() == 0);
	cemu_assert_debug(client.GetCaptureRequestHeight() == 0);
	client.SetCaptureResolution(1920, 1080);
	cemu_assert_debug(client.GetCaptureRequestWidth() == 1920);
	cemu_assert_debug(client.GetCaptureRequestHeight() == 1080);
	client.SetCaptureResolution(0, 0);
}

// TEST-0110 — verifies SPEC-006 (CR-044): the `keyboard_request` demand has
// two canonical wire lines (the `off` one without text or limit), the text
// of the form travels base64url UTF-8 (UTF-16 units of the swkbd),
// `keyboard_input` is strictly validated (known action, `update`-only text,
// <= 2048 bytes), transitions enqueue FIFO for the swkbd thread and the
// pending cap drops the oldest.
void TwinpadClient_keyboard_test()
{
	cemu_assert_debug(TwinpadClient::KeyboardRequestLine(false, "", 0)
		== R"({"type":"keyboard_request","on":false})");
	cemu_assert_debug(TwinpadClient::KeyboardRequestLine(true, "aG9sYQ", 24)
		== R"({"type":"keyboard_request","on":true,"text":"aG9sYQ","max_length":24})");

	// Demanda on/off sin conexión: recuerda el estado sin crashear. El
	// texto del form (UTF-16 → UTF-8 → base64url) queda en la instantánea.
	auto& client = TwinpadClient::Instance();
	const uint16_t form[] = {'h', 'o', 0x00F1, 'a'}; // "hoña"
	const uint8_t hona_utf8[] = {'h', 'o', 0xC3, 0xB1, 'a'};
	client.PublishKeyboardRequest(true, form, 4, 4096);
	cemu_assert_debug(client.m_keyboardDemandOn.load() == true);
	// CR-044: la instantanea de la demanda (techo y texto base64url) vive en
	// el canal de teclado del modulo; el reenvio de ConnectPrimary la lee.
	cemu_assert_debug(client.m_keyboardChannel->GetKeyboardDemandMaxLength() == 4096);
	cemu_assert_debug(client.m_keyboardChannel->GetKeyboardDemandTextBase64Url()
		== TwinpadClient::Base64Url(hona_utf8, sizeof(hona_utf8)));
	client.PublishKeyboardRequest(false, nullptr, 0, 0);
	cemu_assert_debug(client.m_keyboardDemandOn.load() == false);

	// `update` canónico: el texto completo en base64url se decodifica como
	// unidades UTF-16 en orden.
	cemu_assert_debug(client.FeedKeyboardInput(
		R"({"type":"keyboard_input","action":"update","text":"aG9sYQ"})"));
	TwinpadKeyboardPending pending;
	cemu_assert_debug(client.ConsumeKeyboardInput(pending));
	cemu_assert_debug(pending.action == TwinpadKeyboardPending::Action::Update);
	cemu_assert_debug(pending.text.size() == 4);
	if (pending.text.size() == 4)
	{
		cemu_assert_debug(pending.text[0] == 'h' && pending.text[1] == 'o'
			&& pending.text[2] == 'l' && pending.text[3] == 'a');
	}
	cemu_assert_debug(!client.ConsumeKeyboardInput(pending));

	// `update` vacío también es válido: borra todo el texto del form.
	cemu_assert_debug(client.FeedKeyboardInput(R"({\"type\":\"keyboard_input\",\"action\":\"update\",\"text\":\"\"})"));
	cemu_assert_debug(client.ConsumeKeyboardInput(pending));
	cemu_assert_debug(pending.action == TwinpadKeyboardPending::Action::Update);
	cemu_assert_debug(pending.text.empty());

	// `confirm`/`cancel` llegan sin texto; son válidos y consumen una unidad.
	cemu_assert_debug(client.FeedKeyboardInput(R"({"type":"keyboard_input","action":"confirm","text":""})"));
	cemu_assert_debug(client.FeedKeyboardInput(R"({"type":"keyboard_input","action":"cancel","text":""})"));
	cemu_assert_debug(client.ConsumeKeyboardInput(pending));
	cemu_assert_debug(pending.action == TwinpadKeyboardPending::Action::Confirm);
	cemu_assert_debug(pending.text.empty());
	cemu_assert_debug(client.ConsumeKeyboardInput(pending));
	cemu_assert_debug(pending.action == TwinpadKeyboardPending::Action::Cancel);
	cemu_assert_debug(!client.ConsumeKeyboardInput(pending));

	// Estricto (E4): acción desconocida, `confirm` con texto, base64url
	// inválido, `text` ausente — todo se ignora (el vacío con `update`
	// es válido: borra todo el form).
	cemu_assert_debug(!client.FeedKeyboardInput(R"({"type":"keyboard_input","action":"paste","text":""})"));
	cemu_assert_debug(!client.FeedKeyboardInput(R"({"type":"keyboard_input","action":"confirm","text":"aG9sYQ"})"));
	cemu_assert_debug(!client.FeedKeyboardInput(R"({"type":"keyboard_input","action":"update","text":"!!"})"));
	cemu_assert_debug(!client.FeedKeyboardInput(R"({"type":"keyboard_input","action":"update"})"));
	cemu_assert_debug(!client.FeedKeyboardInput(R"({"type":"mic_chunk","samples":32})"));
	cemu_assert_debug(!client.ConsumeKeyboardInput(pending));

	// Cap de pendientes (8): tras 10, sobreviven las últimas 8 en orden.
	for (int i = 0; i < 10; ++i)
	{
		const uint8_t keyA[] = {'A'};
		const std::string text = TwinpadClient::Base64Url(keyA, sizeof(keyA));
		cemu_assert_debug(client.FeedKeyboardInput(
			"{\"type\":\"keyboard_input\",\"action\":\"update\",\"text\":\"" + text + "\"}"));
	}
	TwinpadKeyboardPending drained;
	for (int i = 1; i <= 2; ++i) // las dos primeras se descartaron
		cemu_assert_debug(client.ConsumeKeyboardInput(drained));
	for (int i = 0; i < 8; ++i)
	{
		cemu_assert_debug(client.ConsumeKeyboardInput(drained));
		cemu_assert_debug(drained.action == TwinpadKeyboardPending::Action::Update);
		cemu_assert_debug(drained.text == std::vector<uint16_t>{'A'});
	}
	cemu_assert_debug(!client.ConsumeKeyboardInput(drained));
}

void TwinpadClient_cadence_test()
{
	// TEST-0201 — verifies CR-105: the cadence handed to the encoder as its
	// framerate (bits_per_frame source in h264_vaapi) is a median, so a single
	// hiccup cannot halve it, and the encoder is only recreated on sustained drift.
	std::deque<uint64_t> regular;
	for (uint64_t index = 0; index < 6; ++index)
		regular.push_back(index * 33333);
	cemu_assert_debug(twinpad_cadence::EstimateFps(regular, 60) == 30);

	// Un tiron de 66 ms entre frames de 33 ms no puede fijar la cadencia en 15.
	std::deque<uint64_t> hiccup{0, 33333, 66666, 133332, 166665, 199998, 233331, 266664};
	cemu_assert_debug(twinpad_cadence::EstimateFps(hiccup, 60) == 30);

	// Ventana insuficiente: se conserva el valor previo en vez de una muestra aislada.
	std::deque<uint64_t> young{0, 66000};
	cemu_assert_debug(twinpad_cadence::EstimateFps(young, 28) == 28);

	// Deriva >25%: recrea solo tras 90 frames sostenidos y 10 s de enfriamiento.
	cemu_assert_debug(twinpad_cadence::CadenceOff(30, 15));
	cemu_assert_debug(!twinpad_cadence::CadenceOff(30, 27));
	cemu_assert_debug(!twinpad_cadence::DriftNeedsRecreate(30, 15, 89, 10000000));
	cemu_assert_debug(!twinpad_cadence::DriftNeedsRecreate(30, 15, 90, 9999999));
	cemu_assert_debug(twinpad_cadence::DriftNeedsRecreate(30, 15, 90, 10000000));
	cemu_assert_debug(!twinpad_cadence::DriftNeedsRecreate(30, 29, 500, 10000000));
}
