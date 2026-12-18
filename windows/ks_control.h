#pragma once

// Kernel streaming camera controls: IKsControl and the
// PROPSETID_VIDCAP_CAMERACONTROL properties. ks.h comes before ksmedia.h and
// ksproxy.h. In C++ with MSVC their property set GUIDs are __uuidof()
// expressions, so nothing needs INITGUID or a .lib.

#include <windows.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>

// Gives IKsControl its IID for __uuidof (IID_PPV_ARGS, ComPtr::As, WRL),
// whether or not this SDK's ksproxy.h already does.
struct __declspec(uuid("28F54685-06FD-11D2-B27A-00A0C9223196")) IKsControl;
