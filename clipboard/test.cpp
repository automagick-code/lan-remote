// Tests the shared clipboard on a real Windows desktop, with Explorer as the program that copies and pastes.
// One PC has one clipboard, so the copy tests talk to a scripted other end. The drag tests connect two real ends.
#include "test_common.h"

// ---- The scripted other end ----

struct Peer {
  std::mutex mutex;
  std::vector<Bytes> got;
  std::map<int, Bytes> contents;  // What this end "copied", by kind
  std::map<uint32_t, Bytes> files;
  bool allow = true;
  int asked = 0;
  int refused = 0;
  Engine *engine = nullptr;

  void give(Bytes b) {
    engine->receive(b.data(), b.size());
  }

  // Called by the engine under test
  void on_send(Bytes b) {
    std::unique_lock<std::mutex> lock(mutex);
    Reader in(b.data() + 4, b.size() - 4);
    auto type = static_cast<Message>(in.get<uint8_t>());
    if (type != Message::Get && type != Message::GetFile) {
      got.push_back(b);
      return;
    }
    asked++;
    auto request = in.get<uint32_t>();
    in.get<uint32_t>();
    Bytes out;
    bool ok = allow;
    if (type == Message::Get) {
      auto kind = in.get<uint8_t>();
      ok = ok && contents.count(kind);
      if (ok) {
        out = contents[kind];
      }
    } else {
      auto index = in.get<uint32_t>();
      auto offset = in.get<uint64_t>();
      auto length = in.get<uint32_t>();
      ok = files.count(index) && offset + length <= files[index].size();
      if (ok) {
        out.assign(files[index].begin() + offset, files[index].begin() + offset + length);
      }
    }
    refused += !ok;
    lock.unlock();
    std::thread([=] {
      give(Writer(Message::Data).put(request).put<uint8_t>(ok).put(out.data(), out.size()).finish());
    }).detach();
  }

  bool last_offer(uint32_t &id, uint32_t &kinds) {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = got.rbegin(); it != got.rend(); ++it) {
      Reader in(it->data() + 4, it->size() - 4);
      if (in.get<uint8_t>() == static_cast<uint8_t>(Message::Offer)) {
        id = in.get<uint32_t>();
        kinds = in.get<uint32_t>();
        return true;
      }
    }
    return false;
  }

  bool take(uint32_t request, bool &ok, Bytes &data) {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto &b : got) {
      Reader in(b.data() + 4, b.size() - 4);
      if (in.get<uint8_t>() == static_cast<uint8_t>(Message::Data) && in.get<uint32_t>() == request) {
        ok = in.get<uint8_t>() != 0;
        data.assign(in.p, in.p + in.left);
        return true;
      }
    }
    return false;
  }
};

int wmain() {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  wchar_t temp[MAX_PATH];
  GetTempPathW(MAX_PATH, temp);
  wchar_t full[MAX_PATH];
  GetLongPathNameW(temp, full, MAX_PATH);
  wstring base = wstring(full) + L"clip" + std::to_wstring(GetTickCount64());
  for (auto d : {L"", L"\\source", L"\\source\\folder", L"\\source\\folder\\empty", L"\\pasted", L"\\dragged"}) {
    CreateDirectoryW((base + d).c_str(), nullptr);
  }

  for (auto n : {L"..", L"a\\..\\b", L".. ", L"\\\\server\\x", L"a\\\\b", L"", L"\\x", L"a\\.", L"a\\"}) {
    wstring s = n;
    check(!clean_name(s), "refuses a file name that leaves the folder");
  }
  wstring odd = L"C:\\con.txt\\a|b";
  check(clean_name(odd) && odd == L"C_\\_con.txt\\a_b", "cleans device names and odd characters");

  {
    std::puts("-- Copied on the other PC, pasted here");
    put_clipboard(CF_UNICODETEXT, utf16(L"from before"));
    Peer peer;
    Engine engine({[&](Bytes b) {
                     peer.on_send(std::move(b));
                   },
                   {}},
                  true);
    peer.engine = &engine;
    Bytes data;
    uint32_t id = 0, kinds = 0;
    Sleep(300);
    check(!peer.last_offer(id, kinds), "leaves what was here before the connection alone");

    peer.contents[Text] = utf16(L"hello \u00e9\u4e16");
    peer.contents[Html] = Bytes(100, 'x');
    peer.contents[Image] = bitmap();
    peer.allow = false;
    peer.give(Writer(Message::Offer).put<uint32_t>(1).put<uint32_t>(1 << Text | 1 << Html | 1 << Image).finish());
    check(wait_for([] { return IsClipboardFormatAvailable(CF_UNICODETEXT) && IsClipboardFormatAvailable(marker_format()); }), "programs see that text is there");
    Sleep(1500);
    check(peer.asked == 0, "nothing on Windows asks for the contents by itself");
    check(!read_clipboard(CF_UNICODETEXT, data) && peer.refused > 0, "a program that asks without a paste gets nothing");
    peer.allow = true;
    check(read_clipboard(CF_UNICODETEXT, data) && wstring(reinterpret_cast<wchar_t *>(data.data())) == L"hello \u00e9\u4e16", "text arrives on a paste, even after a refusal");
    check(read_clipboard(CF_DIB, data) && data.size() >= bitmap().size() && !memcmp(data.data(), bitmap().data(), bitmap().size()), "image arrives");
    check(open() && GetClipboardData(CF_BITMAP) != nullptr, "image also works for programs that want a bitmap");
    CloseClipboard();
    auto bad = bitmap();
    bad.resize(200);
    peer.contents[Image] = bad;
    peer.give(Writer(Message::Offer).put<uint32_t>(2).put<uint32_t>(1 << Image).finish());
    Sleep(500);
    check(!read_clipboard(CF_DIB, data), "a damaged image is refused");
    check(!peer.last_offer(id, kinds), "does not offer it back");

    std::puts("-- Files copied on the other PC, pasted into Explorer");
    auto big = noise(37 * 1000 * 1000 + 123, 5);
    peer.files[1] = big;
    peer.files[2] = Bytes {'h', 'i'};
    peer.files[3] = {};
    Writer list(Message::Data);
    struct {
      const wchar_t *name;
      bool dir;
      uint64_t size;
    } entries[] = {{L"stuff", true, 0}, {L"stuff\\big.bin", false, big.size()}, {L"small \u00e9.txt", false, 2}, {L"zero.txt", false, 0}};
    for (auto &e : entries) {
      wstring n = e.name;
      list.put<uint8_t>(e.dir).put(e.size).put<uint64_t>(133000000000000000ull).put(static_cast<uint16_t>(n.size())).put(n.data(), n.size() * 2);
    }
    auto packed = list.finish();
    peer.contents[Files] = Bytes(packed.begin() + 5, packed.end());
    peer.asked = 0;
    peer.give(Writer(Message::Offer).put<uint32_t>(3).put<uint32_t>(1 << Files).finish());
    auto folder = open_folder(base + L"\\pasted", 0, 0, 500, 500);
    check(peer.asked == 0, "Explorer does not read file names before the paste");
    SetForegroundWindow(folder);
    ctrl('V');
    auto target = base + L"\\pasted\\";
    check(wait_for([&] { return read_file(target + L"stuff\\big.bin").size() == big.size() && read_file(target + L"small \u00e9.txt").size() == 2 && GetFileAttributesW((target + L"zero.txt").c_str()) != INVALID_FILE_ATTRIBUTES; }, 30000), "files and folders arrive");
    Sleep(500);
    check(read_file(target + L"stuff\\big.bin") == big, "a 37 MB file is identical");
    check(read_file(target + L"small \u00e9.txt") == Bytes({'h', 'i'}), "a small file is identical");
    shot("pasted");
    PostMessageW(folder, WM_CLOSE, 0, 0);
  }
  Sleep(300);
  check(!IsClipboardFormatAvailable(marker_format()), "placeholders are gone after disconnecting");

  auto one = noise(3000000, 9);
  write_file(base + L"\\source\\one.bin", one);
  write_file(base + L"\\source\\folder\\two.txt", {'2'});

  {
    std::puts("-- Copied here, pasted on the other PC");
    put_clipboard(CF_UNICODETEXT, utf16(L"copied first"));
    Peer peer;
    std::atomic<bool> pasting {false};
    Engine engine({[&](Bytes b) {
                     peer.on_send(std::move(b));
                   },
                   [&] {
                     return pasting.load();
                   }},
                  false);
    peer.engine = &engine;
    uint32_t id = 0, kinds = 0;
    bool ok = false;
    Bytes data;
    put_clipboard(CF_UNICODETEXT, utf16(L"secret"));
    Sleep(500);
    check(!peer.last_offer(id, kinds), "says nothing while the window is not in use");
    engine.set_focused(true);
    check(wait_for([&] { return peer.last_offer(id, kinds); }) && kinds == 1 << Text, "says only that there is text once the window is in use");
    auto ask = [&](uint32_t request, uint8_t kind) {
      peer.give(Writer(Message::Get).put(request).put(id).put(kind).finish());
      return wait_for([&] { return peer.take(request, ok, data); });
    };
    check(ask(1, Text) && !ok && data.empty(), "refuses to send it without a paste");
    pasting = true;
    check(ask(2, Text) && ok && wstring(reinterpret_cast<wchar_t *>(data.data())) == L"secret", "sends it on a paste");
    auto old = id;
    put_clipboard(CF_DIB, bitmap());
    check(wait_for([&] { peer.last_offer(id, kinds); return id != old && (kinds & 1 << Image); }), "announces a new copy while in use");
    peer.give(Writer(Message::Get).put<uint32_t>(3).put(old).put<uint8_t>(Text).finish());
    check(wait_for([&] { return peer.take(3, ok, data); }) && !ok, "an old offer no longer gives anything");
    check(ask(4, Image) && ok && data.size() >= bitmap().size(), "sends an image");

    auto folder = open_folder(base + L"\\source", 0, 0, 500, 500);
    SetForegroundWindow(folder);
    old = id;
    ctrl('A');
    Sleep(500);
    ctrl('C');
    check(wait_for([&] { peer.last_offer(id, kinds); return id != old && kinds == 1 << Files; }), "announces files copied in Explorer");
    pasting = false;
    check(ask(5, Files) && !ok, "refuses to list them without a paste");
    peer.give(Writer(Message::GetFile).put<uint32_t>(6).put(id).put<uint32_t>(0).put<uint64_t>(0).put<uint32_t>(10).finish());
    check(wait_for([&] { return peer.take(6, ok, data); }) && !ok, "refuses to read them without a paste");
    pasting = true;
    check(ask(7, Files) && ok, "lists them on a paste");
    Reader in(data.data(), data.size());
    uint32_t index = 0, one_at = 99, count = 0;
    while (in.left && in.ok) {
      in.get<uint8_t>();
      in.get<uint64_t>();
      in.get<uint64_t>();
      auto n = in.get_string(in.get<uint16_t>());
      if (n == L"one.bin") {
        one_at = index;
      }
      index++;
      count += n == L"folder" || n == L"folder\\two.txt" || n == L"folder\\empty" || n == L"one.bin";
    }
    check(count == 4 && index == 4, "the list has every file and folder, without their full paths");
    peer.give(Writer(Message::GetFile).put<uint32_t>(8).put(id).put(one_at).put<uint64_t>(1000).put<uint32_t>(5000).finish());
    check(wait_for([&] { return peer.take(8, ok, data); }) && ok && data == Bytes(one.begin() + 1000, one.begin() + 6000), "file contents are right");
    PostMessageW(folder, WM_CLOSE, 0, 0);
    Sleep(1000);
  }

  {
    std::puts("-- Dragging between the PCs");
    Engine *there = nullptr;
    std::mutex la, lb;
    Engine here({[&](Bytes b) {
                   std::lock_guard<std::mutex> lock(la);
                   there->receive(b.data(), b.size());
                 },
                 [] {
                   return false;
                 }},
                false);
    Engine other({[&](Bytes b) {
                    std::lock_guard<std::mutex> lock(lb);
                    here.receive(b.data(), b.size());
                  },
                  {}},
                 true);
    there = &other;
    auto to = open_folder(base + L"\\dragged", 0, 380, 1000, 330);
    auto from = open_folder(base + L"\\source", 0, 0, 1000, 370);
    RECT r;
    GetWindowRect(to, &r);
    POINT spot {r.left + 700, r.bottom - 60};

    glide(spot.x, spot.y);
    here.drop({base + L"\\source\\one.bin", base + L"\\source\\folder"});
    check(wait_for([&] { return read_file(base + L"\\dragged\\one.bin").size() == one.size() && GetFileAttributesW((base + L"\\dragged\\folder\\two.txt").c_str()) != INVALID_FILE_ATTRIBUTES; }, 15000), "files dropped on the stream window land where the pointer is");
    Sleep(500);
    check(read_file(base + L"\\dragged\\one.bin") == one, "the dropped file is identical");
    check(GetAsyncKeyState(VK_LBUTTON) >= 0, "the button is not left pressed");
    check(read_file(base + L"\\source\\one.bin") == one, "the original is still there");
    shot("dropped");
    DeleteFileW((base + L"\\dragged\\one.bin").c_str());
    Sleep(1000);

    POINT item {};
    SetForegroundWindow(from);
    check(locate(from, L"one.bin", item) || locate(from, L"one", item), "found the file in Explorer");
    glide(item.x, item.y);
    button(true);
    Sleep(200);
    glide(item.x + 60, item.y + 30);
    here.drag_out();
    Sleep(900);
    glide(spot.x, spot.y);
    Sleep(400);
    shot("dragging");
    check(read_file(base + L"\\dragged\\one.bin").empty(), "nothing lands before the button is let go");
    button(false);
    check(wait_for([&] { return read_file(base + L"\\dragged\\one.bin").size() == one.size(); }, 15000), "a file dragged out of the stream window lands where it is dropped");
    Sleep(500);
    check(read_file(base + L"\\dragged\\one.bin") == one, "the dragged file is identical");
    check(read_file(base + L"\\source\\one.bin") == one, "the original is still there");
    check(GetAsyncKeyState(VK_LBUTTON) >= 0, "the button is not left pressed");

    glide(spot.x, spot.y);
    button(true);
    glide(spot.x - 100, spot.y - 20);
    here.drag_out();
    Sleep(800);
    check(GetAsyncKeyState(VK_LBUTTON) < 0, "dragging something other than a file is left alone");
    button(false);
    PostMessageW(to, WM_CLOSE, 0, 0);
    PostMessageW(from, WM_CLOSE, 0, 0);
  }
  std::printf("%d failed\n", failures);
  std::fflush(stdout);
  ExitProcess(failures != 0);
}
