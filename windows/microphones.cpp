#include "microphones.h"

#include <windows.h>

#include <initguid.h>  // Defines PKEY_Device_FriendlyName in this file.

#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <objbase.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include "logging.h"

using Microsoft::WRL::ComPtr;

namespace microphones {
namespace {

ComPtr<IMMDeviceEnumerator> CreateEnumerator() {
  ComPtr<IMMDeviceEnumerator> enumerator;
  HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
  if (FAILED(hr)) {
    DebugLog("microphones: no device enumerator " + HrToString(hr));
  }
  return enumerator;
}

std::wstring IdOf(IMMDevice* device) {
  LPWSTR text = nullptr;
  if (FAILED(device->GetId(&text)) || !text) return {};
  std::wstring id(text);
  CoTaskMemFree(text);
  return id;
}

std::wstring NameOf(IMMDevice* device) {
  ComPtr<IPropertyStore> store;
  if (FAILED(device->OpenPropertyStore(STGM_READ, &store))) return {};
  PROPVARIANT value;
  PropVariantInit(&value);
  std::wstring name;
  if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) &&
      value.vt == VT_LPWSTR && value.pwszVal) {
    name = value.pwszVal;
  }
  PropVariantClear(&value);
  return name;
}

}  // namespace

std::vector<Microphone> List() {
  std::vector<Microphone> list;
  ComPtr<IMMDeviceEnumerator> enumerator = CreateEnumerator();
  if (!enumerator) return list;

  // The role Camera::CreateCaptureEngine opens when none is chosen.
  std::wstring default_id;
  ComPtr<IMMDevice> default_device;
  if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eMultimedia,
                                                    &default_device))) {
    default_id = IdOf(default_device.Get());
  }

  ComPtr<IMMDeviceCollection> devices;
  UINT count = 0;
  HRESULT hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE,
                                              &devices);
  if (SUCCEEDED(hr)) hr = devices->GetCount(&count);
  if (FAILED(hr)) {
    DebugLog("microphones: listing failed " + HrToString(hr));
    return list;
  }
  for (UINT i = 0; i < count; ++i) {
    ComPtr<IMMDevice> device;
    if (FAILED(devices->Item(i, &device))) continue;
    Microphone microphone;
    microphone.id = IdOf(device.Get());
    if (microphone.id.empty()) continue;
    microphone.name = NameOf(device.Get());
    if (microphone.name.empty()) microphone.name = microphone.id;
    microphone.is_default = microphone.id == default_id;
    list.push_back(microphone);
  }
  return list;
}

bool IsAvailable(const std::wstring& id) {
  ComPtr<IMMDeviceEnumerator> enumerator = CreateEnumerator();
  ComPtr<IMMDevice> device;
  if (!enumerator || FAILED(enumerator->GetDevice(id.c_str(), &device))) {
    return false;
  }
  ComPtr<IMMEndpoint> endpoint;
  EDataFlow flow = eRender;
  DWORD state = 0;
  return SUCCEEDED(device.As(&endpoint)) &&
         SUCCEEDED(endpoint->GetDataFlow(&flow)) && flow == eCapture &&
         SUCCEEDED(device->GetState(&state)) && state == DEVICE_STATE_ACTIVE;
}

}  // namespace microphones
