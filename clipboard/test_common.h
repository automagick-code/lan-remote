// Plays the person and the other programs on a Windows desktop, for the tests.
#pragma once

#include "lan_clipboard.h"

#include <cstdio>
#include <fstream>
#include <uiautomation.h>

using namespace lan_clipboard;
using std::wstring;

inline int failures = 0;

inline void check(bool ok, const char *what) {
  std::printf("%s %s\n", ok ? "[ok]  " : "[FAIL]", what);
  std::fflush(stdout);
  failures += !ok;
}

inline bool wait_for(const std::function<bool()> &done, int milliseconds = 8000) {
  auto end = GetTickCount64() + milliseconds;
  while (GetTickCount64() < end) {
    if (done()) {
      return true;
    }
    Sleep(30);
  }
  return done();
}

// ---- Other programs on this PC ----

inline Bytes utf16(const wstring &s) {
  auto p = reinterpret_cast<const uint8_t *>(s.c_str());
  return Bytes(p, p + s.size() * 2 + 2);
}

inline bool open() {
  return wait_for([] {
    return OpenClipboard(nullptr) != 0;
  }, 1000);
}

inline bool read_clipboard(UINT format, Bytes &out) {
  if (!open()) {
    return false;
  }
  auto h = GetClipboardData(format);
  if (h) {
    auto p = static_cast<uint8_t *>(GlobalLock(h));
    out.assign(p, p + GlobalSize(h));
    GlobalUnlock(h);
  }
  CloseClipboard();
  return h != nullptr;
}

inline void put_clipboard(UINT format, const Bytes &data) {
  open();
  EmptyClipboard();
  auto h = GlobalAlloc(GMEM_MOVEABLE, data.size());
  memcpy(GlobalLock(h), data.data(), data.size());
  GlobalUnlock(h);
  SetClipboardData(format, h);
  CloseClipboard();
}

inline Bytes bitmap() {
  BITMAPINFOHEADER h {sizeof(h), 40, 30, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
  Bytes b(sizeof(h) + 40 * 30 * 4, 0x5A);
  memcpy(b.data(), &h, sizeof(h));
  return b;
}

inline Bytes noise(size_t size, uint32_t seed) {
  Bytes b(size);
  for (auto &c : b) {
    seed = seed * 1664525 + 1013904223;
    c = static_cast<uint8_t>(seed >> 24);
  }
  return b;
}

inline Bytes read_file(const wstring &path) {
  std::ifstream f(path.c_str(), std::ios::binary);
  return Bytes(std::istreambuf_iterator<char>(f), {});
}

inline void write_file(const wstring &path, const Bytes &data) {
  std::ofstream(path.c_str(), std::ios::binary).write(reinterpret_cast<const char *>(data.data()), data.size());
}

inline void key(WORD vk, bool down) {
  INPUT i {};
  i.type = INPUT_KEYBOARD;
  i.ki.wVk = vk;
  i.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
  SendInput(1, &i, sizeof(i));
}

inline void ctrl(char c) {
  key(VK_CONTROL, true);
  key(c, true);
  key(c, false);
  key(VK_CONTROL, false);
}

inline void button(bool down) {
  INPUT i {};
  i.type = INPUT_MOUSE;
  i.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
  SendInput(1, &i, sizeof(i));
}

inline void glide(int x, int y) {
  POINT from;
  GetCursorPos(&from);
  auto w = GetSystemMetrics(SM_CXSCREEN) - 1;
  auto h = GetSystemMetrics(SM_CYSCREEN) - 1;
  for (int n = 1; n <= 20; n++) {
    INPUT i {};
    i.type = INPUT_MOUSE;
    i.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    i.mi.dx = (from.x + (x - from.x) * n / 20) * 65535 / w;
    i.mi.dy = (from.y + (y - from.y) * n / 20) * 65535 / h;
    SendInput(1, &i, sizeof(i));
    Sleep(15);
  }
}

/// Opens a folder in Explorer at a fixed place on the screen.
inline HWND open_folder(const wstring &path, int x, int y, int w, int h) {
  ShellExecuteW(nullptr, L"explore", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  auto name = path.substr(path.find_last_of(L'\\') + 1);
  HWND found = nullptr;
  wait_for([&] {
    for (HWND e = nullptr; (e = FindWindowExW(nullptr, e, L"CabinetWClass", nullptr));) {
      wchar_t title[300];
      GetWindowTextW(e, title, 300);
      if (wstring(title).find(name) == 0) {
        found = e;
      }
    }
    return found != nullptr;
  }, 20000);
  Sleep(2500);
  MoveWindow(found, x, y, w, h, TRUE);
  SetForegroundWindow(found);
  Sleep(1500);
  return found;
}

inline bool locate(HWND window, const wchar_t *name, POINT &at) {
  IUIAutomation *ui = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation), reinterpret_cast<void **>(&ui)))) {
    return false;
  }
  IUIAutomationElement *root = nullptr;
  IUIAutomationElement *item = nullptr;
  IUIAutomationCondition *a = nullptr, *b = nullptr, *both = nullptr;
  VARIANT v;
  v.vt = VT_BSTR;
  v.bstrVal = SysAllocString(name);
  ui->CreatePropertyCondition(UIA_NamePropertyId, v, &a);
  VARIANT t;
  t.vt = VT_I4;
  t.lVal = UIA_ListItemControlTypeId;
  ui->CreatePropertyCondition(UIA_ControlTypePropertyId, t, &b);
  ui->CreateAndCondition(a, b, &both);
  ui->ElementFromHandle(window, &root);
  if (root) {
    root->FindFirst(TreeScope_Descendants, both, &item);
  }
  RECT r {};
  bool ok = item && SUCCEEDED(item->get_CurrentBoundingRectangle(&r));
  at = {std::min<LONG>(r.left + 40, (r.left + r.right) / 2), (r.top + r.bottom) / 2};
  ui->Release();
  return ok;
}

inline void shot(const char *name) {
  std::printf("SHOT %s\n", name);
}
