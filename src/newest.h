#pragma once
// Direct2D, DirectWrite and WIC are part of Windows, so which versions there are depends on the PC. newest() asks for
// each version of an interface in turn, the latest first, down to the one the code needs.
#include <wrl/client.h>

template <class... Newer, class Need, class Make>
bool newest(Microsoft::WRL::ComPtr<Need>& out, Make make) {
  auto ask = [&]<class T>(T*) {
    Microsoft::WRL::ComPtr<T> got;
    if (FAILED(make(IID_PPV_ARGS(&got)))) return false;
    out = got;
    return true;
  };
  return (ask(static_cast<Newer*>(nullptr)) || ... || ask(static_cast<Need*>(nullptr)));
}
