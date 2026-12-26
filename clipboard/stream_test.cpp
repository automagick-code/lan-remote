// Tests the clipboard through a real Moonlight connected to a real Sunshine on the same PC.
// Both would share one clipboard, so this program takes the place of Sunshine's clipboard helper (see fake_helper.cpp).
// Sunshine's own mouse and keyboard input is switched off, or it would act on the window that sends it.
#include "test_common.h"

struct Host {
  std::mutex mutex;
  std::vector<Bytes> got;
  HANDLE in, out;

  void connect() {
    in = CreateNamedPipeW(L"\\\\.\\pipe\\clip-to-test", PIPE_ACCESS_INBOUND, PIPE_TYPE_BYTE, 1, 1 << 20, 1 << 20, 0, nullptr);
    out = CreateNamedPipeW(L"\\\\.\\pipe\\clip-from-test", PIPE_ACCESS_OUTBOUND, PIPE_TYPE_BYTE, 1, 1 << 20, 1 << 20, 0, nullptr);
    ConnectNamedPipe(in, nullptr);
    ConnectNamedPipe(out, nullptr);
    std::thread([this] {
      uint32_t size;
      while (read(&size, 4)) {
        Bytes b(size);
        if (!read(b.data(), size)) {
          return;
        }
        std::lock_guard<std::mutex> lock(mutex);
        got.push_back(std::move(b));
      }
    }).detach();
  }

  bool read(void *to, size_t size) {
    auto p = static_cast<uint8_t *>(to);
    DWORD n;
    for (; size; size -= n, p += n) {
      if (!ReadFile(in, p, static_cast<DWORD>(size), &n, nullptr) || !n) {
        return false;
      }
    }
    return true;
  }

  void send(const Bytes &b) {
    DWORD n;
    WriteFile(out, b.data(), static_cast<DWORD>(b.size()), &n, nullptr);
  }

  /// Waits for the next message of a type, and removes everything before it.
  bool next(Message type, Bytes &rest, int milliseconds = 8000) {
    return wait_for([&] {
      std::lock_guard<std::mutex> lock(mutex);
      for (size_t i = 0; i < got.size(); i++) {
        if (got[i][0] == static_cast<uint8_t>(type)) {
          rest.assign(got[i].begin() + 1, got[i].end());
          got.erase(got.begin(), got.begin() + i + 1);
          return true;
        }
      }
      return false;
    }, milliseconds);
  }

  uint32_t requests = 1000;

  bool get(uint32_t offer, uint8_t kind, Bytes &data) {
    send(Writer(Message::Get).put(++requests).put(offer).put(kind).finish());
    Bytes rest;
    if (!next(Message::Data, rest, 15000)) {
      return false;
    }
    data.assign(rest.begin() + 5, rest.end());
    return rest[4] != 0;
  }
};

static uint32_t number(const Bytes &b, size_t at) {
  uint32_t n = 0;
  if (b.size() >= at + 4) {
    memcpy(&n, b.data() + at, 4);
  }
  return n;
}

static void click(HWND window, int x, int y) {
  SetForegroundWindow(window);
  glide(x, y);
  button(true);
  Sleep(50);
  button(false);
  Sleep(500);
}

int wmain(int, wchar_t **argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  wstring base = argv[1];  // An empty folder
  CreateDirectoryW((base + L"\\files").c_str(), nullptr);
  CreateDirectoryW((base + L"\\landing").c_str(), nullptr);
  auto one = noise(5000000, 3);
  write_file(base + L"\\files\\one.bin", one);
  put_clipboard(CF_UNICODETEXT, utf16(L"copied before connecting"));

  Host host;
  std::puts("waiting for Moonlight");
  std::fflush(stdout);
  host.connect();
  check(true, "Moonlight connected and Sunshine started the helper");
  auto stream = FindWindowW(L"SDL_app", nullptr);
  check(stream != nullptr, "found the stream window");
  Sleep(5000);
  MoveWindow(stream, 0, 0, 480, 380, TRUE);
  Sleep(500);
  click(stream, 240, 200);

  Bytes m, data;
  check(host.next(Message::Offer, m) && number(m, 4) == 1 << Text, "Moonlight announces that text was copied");
  auto id = number(m, 0);
  check(!host.get(id, Text, data), "and refuses to send it before a paste");
  ctrl('V');
  Sleep(200);
  check(host.get(id, Text, data) && wstring(reinterpret_cast<wchar_t *>(data.data())) == L"copied before connecting", "and sends it after Ctrl+V in the window");
  Sleep(5500);
  check(!host.get(id, Text, data), "and refuses again a few seconds later");

  auto folder = open_folder(base + L"\\files", 490, 0, 530, 370);
  put_clipboard(CF_UNICODETEXT, utf16(L"copied elsewhere"));
  check(!host.next(Message::Offer, m, 1500), "says nothing while another window is in use");
  click(stream, 240, 200);
  check(host.next(Message::Offer, m), "announces it once the stream window is in use again");

  std::puts("-- From the other PC");
  host.send(Writer(Message::Offer).put<uint32_t>(50).put<uint32_t>(1 << Text).finish());
  check(wait_for([] { return IsClipboardFormatAvailable(marker_format()) != 0; }), "a copy on the other PC reaches this one");
  std::atomic<bool> answering {true};
  std::atomic<int> asked {0};
  std::thread answers([&] {
    Bytes q;
    while (answering) {
      if (host.next(Message::Get, q, 200)) {
        asked++;
        std::printf("asked for kind %d\n", q[8]);
        auto text = utf16(L"from the other PC");
        host.send(Writer(Message::Data).put(number(q, 0)).put<uint8_t>(1).put(text.data(), text.size()).finish());
      }
    }
  });
  Sleep(2000);
  std::printf("asked %d times before the paste\n", asked.load());
  check(read_clipboard(CF_UNICODETEXT, data) && wstring(reinterpret_cast<wchar_t *>(data.data())) == L"from the other PC", "and pastes here");
  answering = false;
  answers.join();

  std::puts("-- Dragging");
  POINT item {};
  SetForegroundWindow(folder);
  check(locate(folder, L"one.bin", item) || locate(folder, L"one", item), "found the file in Explorer");
  glide(item.x, item.y);
  button(true);
  Sleep(200);
  glide(item.x - 40, item.y + 30);
  glide(240, 200);
  Sleep(500);
  shot("dragging in");
  button(false);
  check(host.next(Message::Drop, m), "a file dragged from Explorer onto the stream window is dropped on the other PC");
  id = number(m, 0);
  check(host.get(id, Files, data) && data.size() > 17, "without needing a paste");
  host.send(Writer(Message::GetFile).put<uint32_t>(7).put(id).put<uint32_t>(0).put<uint64_t>(4000000).put<uint32_t>(1000000).finish());
  check(host.next(Message::Data, m) && Bytes(m.begin() + 5, m.end()) == Bytes(one.begin() + 4000000, one.end()), "with the right contents");

  PostMessageW(folder, WM_CLOSE, 0, 0);
  folder = open_folder(base + L"\\landing", 540, 0, 480, 370);
  click(stream, 240, 200);
  glide(200, 200);
  button(true);
  Sleep(200);
  glide(400, 220);
  check(!host.next(Message::DragOut, m, 500), "dragging inside the window stays there");
  glide(780, 250);
  check(host.next(Message::DragOut, m), "leaving the window with the button down is reported");
  host.send(Writer(Message::DragOffer).put<uint32_t>(60).finish());
  std::thread([&] {
    Bytes q;
    if (!host.next(Message::Get, q, 20000)) {
      return;
    }
    wstring name = L"dragged.bin";
    host.send(Writer(Message::Data).put(number(q, 0)).put<uint8_t>(1).put<uint8_t>(0).put<uint64_t>(one.size()).put<uint64_t>(133000000000000000ull).put<uint16_t>(11).put(name.data(), 22).finish());
    while (host.next(Message::GetFile, q, 5000)) {
      Reader r(q.data(), q.size());
      auto request = r.get<uint32_t>();
      r.get<uint32_t>();
      r.get<uint32_t>();
      auto offset = r.get<uint64_t>();
      auto length = r.get<uint32_t>();
      host.send(Writer(Message::Data).put(request).put<uint8_t>(1).put(one.data() + offset, length).finish());
    }
  }).detach();
  Sleep(1000);
  glide(800, 280);
  Sleep(500);
  shot("dragging out");
  button(false);
  check(wait_for([&] { return read_file(base + L"\\landing\\dragged.bin").size() == one.size(); }, 15000), "a file dragged out of the stream window lands in Explorer");
  Sleep(500);
  check(read_file(base + L"\\landing\\dragged.bin") == one, "and is identical");
  check(GetAsyncKeyState(VK_LBUTTON) >= 0, "the button is not left pressed");

  host.send(Writer(Message::DragOffer).put<uint32_t>(61).finish());
  Sleep(500);
  check(GetAsyncKeyState(VK_LBUTTON) >= 0, "the other PC can't start a drag by itself");
  std::printf("%d failed\n", failures);
  std::fflush(stdout);
  ExitProcess(failures != 0);
}
