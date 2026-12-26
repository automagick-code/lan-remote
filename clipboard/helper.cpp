/**
 * @file helper.cpp
 * @brief Runs in the signed-in person's session on the controlled PC and looks after its clipboard.
 *
 * Sunshine starts one per connection and passes the other PC's bytes through stdin and stdout. Sunshine itself
 * runs with system rights, so the clipboard and files are handled here, with only the person's own rights.
 */
#include "lan_clipboard.h"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  auto input = GetStdHandle(STD_INPUT_HANDLE);
  auto output = GetStdHandle(STD_OUTPUT_HANDLE);
  if (GetFileType(input) != FILE_TYPE_PIPE || GetFileType(output) != FILE_TYPE_PIPE) {
    return 1;
  }
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  std::mutex writing;
  lan_clipboard::Engine engine({[&](lan_clipboard::Bytes bytes) {
                                  std::lock_guard<std::mutex> lock(writing);
                                  DWORD put = 0;
                                  for (size_t done = 0; done < bytes.size(); done += put) {
                                    auto count = static_cast<DWORD>(std::min<size_t>(bytes.size() - done, 65536));
                                    if (!WriteFile(output, bytes.data() + done, count, &put, nullptr)) {
                                      return;
                                    }
                                  }
                                },
                                {}},
                               true);

  uint8_t buffer[65536];
  DWORD got = 0;
  while (ReadFile(input, buffer, sizeof(buffer), &got, nullptr) && got > 0 && engine.receive(buffer, got)) {
  }
  return 0;
}
