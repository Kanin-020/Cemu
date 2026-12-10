#include "input/api/Twinpad/TwinpadControllerProvider.h"
#include "input/api/Twinpad/TwinpadController.h"
#include "Cafe/Twinpad/Client/TwinpadClient.h"

std::vector<std::shared_ptr<ControllerBase>> TwinpadControllerProvider::get_controllers()
{
	// CR-174: un dispositivo por jugador (1 y 2). Siempre listados para poder
	// seleccionarlos; raw_state() devuelve vacío mientras el cliente no está
	// vinculado.
	std::vector<std::shared_ptr<ControllerBase>> result;
	result.emplace_back(std::make_shared<TwinpadController>(0));
	result.emplace_back(std::make_shared<TwinpadController>(1));
	return result;
}
