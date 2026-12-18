#include "auto_exposure_priority.h"

#include <wrl/client.h>

#include "ks_control.h"

namespace {

class KsAutoExposurePriority : public frame_rate_hold::AutoExposurePriority {
 public:
  explicit KsAutoExposurePriority(Microsoft::WRL::ComPtr<IKsControl> control)
      : control_(std::move(control)) {}

  bool Get(int32_t* value) override {
    KSPROPERTY_CAMERACONTROL_S property = Property(KSPROPERTY_TYPE_GET);
    ULONG returned = 0;
    HRESULT hr = control_->KsProperty(&property.Property, sizeof(property),
                                      &property, sizeof(property), &returned);
    if (FAILED(hr)) return false;
    *value = static_cast<int32_t>(property.Value);
    return true;
  }

  bool Set(int32_t value) override {
    KSPROPERTY_CAMERACONTROL_S property = Property(KSPROPERTY_TYPE_SET);
    property.Value = static_cast<LONG>(value);
    property.Flags = KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
    ULONG returned = 0;
    return SUCCEEDED(control_->KsProperty(&property.Property,
                                          sizeof(property), &property,
                                          sizeof(property), &returned));
  }

 private:
  static KSPROPERTY_CAMERACONTROL_S Property(ULONG type) {
    KSPROPERTY_CAMERACONTROL_S property = {};
    property.Property.Set = PROPSETID_VIDCAP_CAMERACONTROL;
    property.Property.Id = KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY;
    property.Property.Flags = type;
    return property;
  }

  Microsoft::WRL::ComPtr<IKsControl> control_;
};

}  // namespace

std::unique_ptr<frame_rate_hold::AutoExposurePriority> OpenAutoExposurePriority(
    IMFMediaSource* source) {
  if (source == nullptr) return nullptr;
  Microsoft::WRL::ComPtr<IKsControl> control;
  if (FAILED(source->QueryInterface(IID_PPV_ARGS(&control)))) return nullptr;
  return std::make_unique<KsAutoExposurePriority>(std::move(control));
}
