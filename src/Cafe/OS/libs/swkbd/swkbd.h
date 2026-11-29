#include "Cafe/OS/RPL/COSModule.h"

void swkbd_render(bool mainWindow);
bool swkbd_hasKeyboardInputHook();
// CR-165: el teclado físico del PC solo alimenta el form sin Twinpad conectado.
bool swkbd_localKeyboardInputAllowed();
void swkbd_keyInput(uint32 keyCode);

namespace swkbd
{
	COSModule* GetModule();
}
