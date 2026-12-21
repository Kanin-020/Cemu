#include "Common/precompiled.h"
#include <twinpad_client.h>
#include "Cafe/Twinpad/Client/TwinpadClient.h"
#include "input/api/Controller.h"
#include "input/emulated/VPADController.h"
#include "Cafe/Twinpad/Core/TwinpadVideoMetrics.h"
#include "Cafe/Twinpad/Video/TwinpadCameraDecoder.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"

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

void TwinpadClient_hud_line_test(); // CR-147 (TEST-0258)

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

// TEST-0289 — verifies SPEC-006 §7 (CR-178/CR-187): el anuncio de Cemu NO
// declara `input_consumption`, para que el Servidor siga espejando el reporte
// en el DualSense virtual y esa ruta quede disponible para los VPAD que no usan
// Twinpad; la inyección directa se acota a los VPAD mapeados con Twinpad. Sigue
// siendo una única línea NDJSON con su `game_id` y las demás capabilities.
void TwinpadClient_announce_test()
{
	const std::string announce = TwinpadClient::AnnounceLine();
	cemu_assert_debug(announce == R"announce({"type":"game_announce","game_id":"cemu","game_name":"Cemu (experimental)","capabilities":["second_screen","audio"]})announce");
	cemu_assert_debug(announce.find('\n') == std::string::npos);
	cemu_assert_debug(announce.find("input_consumption") == std::string::npos);
}

// TEST-0292 — verifies SPEC-006 §7 (CR-106/CR-182): el snapshot que el SDK
// repite en cada sondeo se deduplica por `seq` idéntico, pero un `seq` menor
// tras `input_reset` (misma conexión o título nuevo) sí se aplica. Antes el
// filtro `<=` dejaba los controles muertos al reiniciarse la secuencia.
void TwinpadClient_input_snapshot_test()
{
	auto& client = TwinpadClient::Instance();
	{
		std::scoped_lock lock(client.m_inputMutex);
		client.m_inputStates = {};
		client.m_hasInputSeq = {};
		client.m_pendingMotionSamples.clear();
	}

	twinpad_input input{};
	input.player = 1;
	input.dpad = TWINPAD_DPAD_NEUTRAL;
	input.seq = 100;
	input.buttons = 0x0100;
	input.has_motion = 1;
	input.motion_timestamp_us = 1'000'000;
	client.ApplyInputSnapshot(input);
	cemu_assert_debug(client.m_inputStates[0].seq == 100);
	cemu_assert_debug(client.m_pendingMotionSamples.size() == 1);

	// `take_input` devuelve el mismo snapshot en cada poll: no debe duplicar
	// muestras de motion ni reescribir el estado.
	client.ApplyInputSnapshot(input);
	cemu_assert_debug(client.m_pendingMotionSamples.size() == 1);

	// Sesión nueva sin reconectar el socket: el SDK limpia su filtro con
	// `input_reset` y la secuencia vuelve a empezar; el adaptador debe aceptarla.
	input.seq = 0;
	input.buttons = 0x0200;
	input.motion_timestamp_us = 1'020'000;
	client.ApplyInputSnapshot(input);
	cemu_assert_debug(client.m_inputStates[0].seq == 0);
	cemu_assert_debug(client.m_inputStates[0].buttons == 0x0200);
	cemu_assert_debug(client.m_pendingMotionSamples.size() == 2);
	cemu_assert_debug(client.m_pendingMotionSamples.back().seq == 0);

	{
		std::scoped_lock lock(client.m_inputMutex);
		client.m_inputStates = {};
		client.m_hasInputSeq = {};
		client.m_pendingMotionSamples.clear();
	}
}

class TwinpadScopeTestController : public ControllerBase
{
public:
	explicit TwinpadScopeTestController(InputAPI::Type api)
		: ControllerBase("test", "Test"), m_api(api)
	{
	}

	bool is_connected() override { return true; }
	ControllerState raw_state() override { return {}; }
	std::string_view api_name() const override { return "Test"; }
	InputAPI::Type api() const override { return m_api; }

private:
	InputAPI::Type m_api;
};

// TEST-0293 — verifies SPEC-006 §7 (CR-187): la inyección directa de Twinpad
// solo reemplaza a los controladores de un VPAD mapeado con Twinpad; un VPAD
// con DualSense/SDL conserva su ruta normal y ese mando sigue operativo.
void VPADController_twinpad_scope_test()
{
	VPADController vpad(0);
	cemu_assert_debug(vpad.uses_twinpad_direct()); // sin controladores: VPAD directo

	vpad.add_controller(std::make_shared<TwinpadScopeTestController>(InputAPI::SDLController));
	cemu_assert_debug(!vpad.uses_twinpad_direct());

	vpad.add_controller(std::make_shared<TwinpadScopeTestController>(InputAPI::Twinpad));
	cemu_assert_debug(vpad.uses_twinpad_direct());
}

// TEST-0103 — verifies SPEC-006 (CR-035/CR-183): la demanda de micrófono usa
// las dos líneas canónicas del wire y el PCM lo entrega el SDK. Cemu solo
// declara la demanda y consume con su colchón; el parseo estricto de
// `mic_chunk` y la cola FIFO se verifican en el test del SDK.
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

	// Sin SDK conectado no hay PCM que consumir: el HLE conserva su fuente local.
	int16_t sink[96] = {};
	cemu_assert_debug(!TwinpadClient::Instance().ConsumeMicSamples(sink, 96));
	cemu_assert_debug(!TwinpadClient::Instance().ConsumeMicSamples(nullptr, 96));
	cemu_assert_debug(!TwinpadClient::Instance().ConsumeMicSamples(sink, 0));
}

// TEST-0110 — verifies SPEC-006 (CR-044/CR-184): Cemu ya no parsea ni encola
// `keyboard_input` (lo valida el SDK); aquí se comprueba la línea canónica
// `keyboard_request` con el mismo serializador del SDK y que la demanda se
// declara sin conexión sin entregar transiciones.
void TwinpadClient_keyboard_test()
{
	cemu_assert_debug(TwinpadClient::KeyboardRequestLine(false, "", 0, 0)
		== R"({"type":"keyboard_request","on":false})");
	cemu_assert_debug(TwinpadClient::KeyboardRequestLine(true, "hola", 4, 24)
		== R"({"type":"keyboard_request","on":true,"text":"aG9sYQ","max_length":24})");

	auto& client = TwinpadClient::Instance();
	const uint16_t form[] = {'h', 'o', 0x00F1, 'a'}; // "hoña"
	client.PublishKeyboardRequest(true, form, 4, 4096);
	cemu_assert_debug(client.m_keyboardDemandOn.load() == true);
	client.PublishKeyboardRequest(false, nullptr, 0, 0);
	cemu_assert_debug(client.m_keyboardDemandOn.load() == false);

	// Sin conexión el SDK no tiene transiciones que entregar.
	TwinpadKeyboardPending pending;
	cemu_assert_debug(!client.ConsumeKeyboardInput(pending));
}
