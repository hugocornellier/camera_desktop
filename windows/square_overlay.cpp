#include "square_overlay.h"

#include <wincodec.h>
#include <wrl/client.h>

#include <utility>

#include "logging.h"

using Microsoft::WRL::ComPtr;

std::shared_ptr<const square_crop::Overlay> DecodeSquareOverlay(
    const std::vector<uint8_t>& data, int size) {
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapDecoder> decoder;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICFormatConverter> bgra;
  UINT width = 0, height = 0;
  HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
  if (SUCCEEDED(hr)) hr = wic->CreateStream(&stream);
  if (SUCCEEDED(hr)) {
    // The stream only reads: the API just takes a non-const pointer.
    hr = stream->InitializeFromMemory(const_cast<BYTE*>(data.data()),
                                      static_cast<DWORD>(data.size()));
  }
  if (SUCCEEDED(hr)) {
    hr = wic->CreateDecoderFromStream(stream.Get(), nullptr,
                                      WICDecodeMetadataCacheOnDemand, &decoder);
  }
  if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
  if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&bgra);
  if (SUCCEEDED(hr)) {
    hr = bgra->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                          WICBitmapDitherTypeNone, nullptr, 0.0,
                          WICBitmapPaletteTypeCustom);
  }
  if (SUCCEEDED(hr)) hr = bgra->GetSize(&width, &height);
  std::vector<uint8_t> pixels;
  if (SUCCEEDED(hr)) {
    const UINT stride = width * 4;
    pixels.resize(static_cast<size_t>(stride) * height);
    hr = bgra->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()),
                          pixels.data());
  }
  if (FAILED(hr) || pixels.empty()) {
    DebugLog("DecodeSquareOverlay: failed " + HrToString(hr));
    return nullptr;
  }
  return std::make_shared<const square_crop::Overlay>(square_crop::MakeOverlay(
      std::move(pixels), static_cast<int>(width), static_cast<int>(height),
      size));
}
