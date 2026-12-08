#include <cmath>
#include <cstring>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <huxerui/huxerui.h>
#include <huxerui/terminal.h>
#include <huxerui/testing/ui_test.h>

#include "../src/windows_command.h"

using namespace huxerui;
using namespace huxerui::terminal;
using namespace huxerui::testing;
using namespace std::chrono_literals;

namespace {

void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

struct Fixture {
  State<std::optional<TerminalSession>> session;
  State<bool> visible;
  std::vector<std::string> arguments;
  std::shared_ptr<Clipboard> clipboard;
  TerminalStyle style;
  std::function<void()> start;
};

std::weak_ptr<Fixture> active_fixture;

[[huxerui::composable]]
View Content(const std::shared_ptr<Fixture>& fixture) {
  Lifecycle([fixture] {
    fixture->start();
    return [] {};
  });
  const bool visible = fixture->visible;
  const std::optional<TerminalSession> current = fixture->session;
  if (!visible || !current) return Text("Unmounted");
  return Terminal(*current, fixture->style).Key("terminal").With(Grow());
}

View Root() { return Content(active_fixture.lock()); }

Application TestApp(std::shared_ptr<Fixture> fixture, std::function<void()> start) {
  fixture->start = std::move(start);
  return Application{
      Root,
      {.show_debug_overlay = false, .application_hooks = {[fixture](ApplicationContext&) {
        fixture->session = State<std::optional<TerminalSession>>{std::optional<TerminalSession>{}};
        fixture->visible = State<bool>{true};
        active_fixture = fixture;
      }}}
  };
}

bool HasText(UiTest& ui, std::string text) {
  return ui.FindSemantics(UiSemanticSelector::Label(text)).Exists();
}

void Wait(UiTest& ui, const std::function<bool()>& condition, const char* message) {
  try {
    ui.PumpUntil(condition, {.step = 5ms});
  } catch (const UiTestFailure&) {
    throw std::runtime_error(message);
  }
}

void Commit(UiTest& ui, std::string text, std::optional<TextRange> target = {}) {
  const auto input = ui.ActiveTextInput();
  Check(input.has_value(), "Terminal must own the text-input session");
  const auto result = ui.SendTextInput({input->session_id, {{
      .kind = TextInputCommandKind::CommitText, .target = target, .text = std::move(text),
  }}});
  Check(result.result_code == TextInputResultCode::Ok, "Accept committed text");
  ui.Pump();
}

void Commands() {
  auto fixture = std::make_shared<Fixture>();
  const auto app = TestApp(fixture, [weak_fixture = std::weak_ptr(fixture)] {
    const auto fixture = weak_fixture.lock();
    auto session = CreateCommandSession({
        .prompt = "$ ",
        .commands = {
            {.name = "echo", .help = "Print arguments",
             .handler = [weak = std::weak_ptr(fixture)](TerminalCommandContext context) -> Task<int> {
               if (auto model = weak.lock()) model->arguments = context.arguments;
               auto result = co_await context.output.WriteAsync("OUTPUT\n");
               co_return result.Succeeded() ? 0 : 1;
             }},
            {.name = "wait", .help = "Wait for cancellation",
             .handler = [](TerminalCommandContext context) -> Task<int> {
               while (!context.stop_token.stop_requested()) co_await Delay(10ms);
               co_return 1;
             }},
        },
    });
    fixture->session = std::move(session).Value();
  });
  UiTest ui(app, {.viewport = {520, 320}});
  ui.Pump();
  auto terminal = ui.Find(UiSelector::Key("terminal"));
  terminal.Tap();
  const auto input = ui.ActiveTextInput();
  Check(input.has_value(), "Terminal must own the text-input session");
  Commit(ui, "echo \"two words\" ''");
  auto composed = ui.SendTextInput({input->session_id, {{
      .kind = TextInputCommandKind::UpdateComposition, .text = " \xE4\xB8\xAD",
  }}});
  Check(composed.result_code == TextInputResultCode::Ok, "Accept IME preedit");
  Check(ui.ActiveTextInput()->composition.has_value(), "Retain provisional input");
  auto committed = ui.SendTextInput({input->session_id, {{
      .kind = TextInputCommandKind::CommitText, .text = " \xE4\xB8\xAD",
  }}});
  Check(committed.result_code == TextInputResultCode::Ok, "Commit IME text");
  ui.PressKey(Key::Enter);
  Wait(ui, [&] { return HasText(ui, "OUTPUT"); }, "Publish command output");
  Check(fixture->arguments == std::vector<std::string>{"two words", "", "\xE4\xB8\xAD"}, "Parse quoted arguments");
  ui.PressKey(Key::ArrowUp);
  Check(HasText(ui, "$ echo \"two words\" '' \xE4\xB8\xAD"), "Recall history inline");
  fixture->visible = false;
  ui.Pump();
  fixture->visible = true;
  ui.Pump();
  Check(HasText(ui, "OUTPUT"), "Retain screen across detach");
  terminal.Tap();
  Check(HasText(ui, "$ echo \"two words\" '' \xE4\xB8\xAD"), "Retain draft across detach");
  const auto recalled = ui.ActiveTextInput();
  Check(recalled.has_value(), "Terminal restores input focus");
  Commit(ui, "wait", TextRange{0, recalled->selection.active});
  ui.PressKey(Key::Enter);
  Wait(ui, [&] { return fixture->session->value().Snapshot().active_command.has_value(); }, "Start cancellable command");
  ui.PressKey(Key::C, {.control = true});
  Wait(ui, [&] { return !fixture->session->value().Snapshot().active_command; }, "Finish cancelled command");
  Check(HasText(ui, "^C"), "Show cancellation in the grid");
}

void CopyScrollback() {
  constexpr Size viewport{360, 240};
  auto fixture = std::make_shared<Fixture>();
  const auto app = TestApp(fixture, [weak = std::weak_ptr(fixture)] {
    const auto fixture = weak.lock();
    fixture->clipboard = UseApplication().Clipboard();
    auto session = CreateCommandSession({
        .prompt = "$ ",
        .commands = {{
            .name = "lines",
            .handler = [weak](TerminalCommandContext context) -> Task<int> {
              const auto fixture = weak.lock();
              const auto size = fixture->session->value().Snapshot().size;
              std::string text(size.columns - 1, 'a');
              text += " bcd\n";
              text += std::string(size.columns, 'h') + "\nend\n";
              for (int row = 0; row < size.rows + 1; ++row) text += "later\n";
              co_return (co_await context.output.WriteAsync(std::move(text))).Succeeded() ? 0 : 1;
            },
        }},
    });
    fixture->session = std::move(session).Value();
  });
  UiTest ui(app, {.viewport = viewport});
  ui.PumpUntil([&] {
    return fixture->session->has_value() && fixture->session->value().Snapshot().size != TerminalSize{};
  });
  const auto size = fixture->session->value().Snapshot().size;
  Check(size.rows >= 6 && size.columns >= 8, "Terminal viewport must fit the copied lines");
  ui.Find(UiSelector::Key("terminal")).Tap();
  Commit(ui, "lines");
  ui.PressKey(Key::Enter);
  Wait(ui, [&] { return HasText(ui, "later") && !fixture->session->value().Snapshot().active_command; },
       "Write lines into scrollback");
  const std::string start(size.columns - 1, 'a');
  Check(!HasText(ui, start) && !HasText(ui, "end"), "The copied range must be in scrollback");
  const auto show_history = [&] {
    ui.PressKey(Key::PageUp, {.shift = true});
    ui.PressKey(Key::PageUp, {.shift = true});
  };
  float row_height = 0;
  const auto copy = [&] {
    const auto first = ui.FindSemantics(UiSemanticSelector::Label(start)).One().bounds;
    const auto last = ui.FindSemantics(UiSemanticSelector::Label("end")).One().bounds;
    const float cell_width = first.width / size.columns;
    row_height = first.height;
    ui.Drag({first.x + cell_width / 2, first.y + first.height / 2},
            {last.x + cell_width * 2.5F, last.y + last.height / 2},
            {.pointer = {.device_kind = PointerDeviceKind::Mouse}});
    Check(fixture->clipboard->WriteText("previous clipboard"), "Seed the test clipboard before copying");
    ui.PressKey(Key::C, {.shift = true, .control = true});
    return fixture->clipboard->ReadText();
  };
  const auto expected = start + " bcd\n" + std::string(size.columns, 'h') + "\nend";
  show_history();
  Check(copy() == expected, "Copy joins soft wraps and preserves hard breaks in scrollback");
  Commit(ui, "typing");
  Check(HasText(ui, "$ typing") && !HasText(ui, start), "Committed input returns to the live prompt");

  const auto grow = [&](int rows) {
    ui.SetWindowMetrics({.viewport = {viewport.width, viewport.height + rows * row_height}});
    Wait(ui, [&] { return fixture->session->value().Snapshot().size.rows == size.rows + rows; },
         "Resize the terminal to restore rows from scrollback");
    ui.PressKey(Key::End, {.shift = true});
  };
  grow(5);
  Check(!HasText(ui, start) && HasText(ui, "bcd"), "The soft wrap must cross from scrollback into the screen");
  show_history();
  Check(copy() == expected, "Copy joins the soft wrap across the scrollback boundary");

  grow(6);
  Check(HasText(ui, start), "The entire copied range must be back on the screen");
  Check(copy() == expected, "Copy preserves line breaks when scrollback rows return to the screen");
}

struct TransportTrace {
  std::vector<TerminalSize> sizes;
  std::string written;
  std::size_t chunks_read = 0;
  bool closed = false;
  bool keep_open = false;
};

class MemoryBackend final : public TerminalBackend {
public:
  MemoryBackend(std::shared_ptr<TransportTrace> trace, std::span<const std::string_view> chunks)
      : trace_(std::move(trace)), chunks_(chunks) {}

  Task<TerminalResult<TerminalRead>> ReadAsync(std::size_t maximum_bytes) override {
    co_await Delay(25ms);
    if (trace_->closed) {
      co_return TerminalResult<TerminalRead>::Failure({TerminalErrorCode::Closed, "Closed"});
    }
    if (trace_->chunks_read == chunks_.size()) {
      if (trace_->keep_open) {
        while (!trace_->closed) co_await Delay(25ms);
        co_return TerminalResult<TerminalRead>::Failure({TerminalErrorCode::Closed, "Closed"});
      }
      co_return TerminalResult<TerminalRead>::Success(TerminalExit{TerminalExitReason::Exited, 7});
    }
    const auto text = chunks_[trace_->chunks_read++];
    Check(text.size() <= maximum_bytes, "Transport respected read limit");
    Bytes bytes(text.size());
    std::memcpy(bytes.data(), text.data(), text.size());
    co_return TerminalResult<TerminalRead>::Success(std::move(bytes));
  }

  Task<TerminalResult<void>> WriteAsync(Bytes bytes) override {
    trace_->written.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    co_return TerminalResult<void>::Success();
  }

  Task<TerminalResult<void>> ResizeAsync(TerminalSize size) override {
    trace_->sizes.push_back(size);
    co_return TerminalResult<void>::Success();
  }

  Task<TerminalResult<void>> CloseAsync() override {
    trace_->closed = true;
    co_return TerminalResult<void>::Success();
  }

private:
  std::shared_ptr<TransportTrace> trace_;
  std::span<const std::string_view> chunks_;
};

void Transport() {
  static constexpr std::array<std::string_view, 5> chunks{
      "\x1b[3", "2m\xE4", "\xB8\xAD\x1b[0m\r\n", "\x1b[?1049hALT", "\x1b[?1049l\x1b[97mTAIL",
  };
  auto fixture = std::make_shared<Fixture>();
  std::array<Color, 16> ansi{};
  ansi[2] = Color{0.25F, 0.5F, 0.75F, 1.0F};
  ansi[15] = Color{0.75F, 0.5F, 0.25F, 1.0F};
  fixture->style.ansi = ansi;
  auto trace = std::make_shared<TransportTrace>();
  const auto app = TestApp(fixture, [weak_fixture = std::weak_ptr(fixture), trace] {
    const auto fixture = weak_fixture.lock();
    UseApplicationTaskScope().Launch([fixture, trace]() -> Task<void> {
      auto result = co_await OpenTransportAsync(std::make_unique<MemoryBackend>(trace, chunks));
      fixture->session = std::move(result).Value();
    });
  });
  UiTest ui(app, {.viewport = {520, 320}});
  Wait(ui, [&] { return HasText(ui, "ALT"); }, "Enter the alternate screen");
  Check(!HasText(ui, "\xE4\xB8\xAD"), "Alternate screen hides the main screen");
  Wait(ui, [&] { return fixture->session->has_value() &&
      fixture->session->value().Snapshot().status == TerminalStatus::Exited; }, "Observe transport exit");
  Check(HasText(ui, "\xE4\xB8\xAD") && HasText(ui, "TAIL"), "Restore main screen and drain the last chunk");
  const auto paint = ui.CaptureSnapshot().ToString();
  Check(paint.find("red=0.250000") != std::string::npos && paint.find("red=0.750000") != std::string::npos,
        "Render standard and bright ANSI overrides");
  Check(fixture->session->value().Snapshot().exit->code == 7 && trace->closed, "Publish exit and release the transport");
  Check(trace->sizes.size() >= 2 && trace->sizes.front() == TerminalSize{}, "Apply initial and mounted grid sizes");
}

void CursorVisibility() {
  static constexpr std::array<std::string_view, 4> chunks{"prompt> ", "\x1b[?25l", "x", "\x1b[?25h"};
  auto fixture = std::make_shared<Fixture>();
  fixture->style.cursor = Color{0.125F, 0.375F, 0.625F, 1.0F};
  const auto trace = std::make_shared<TransportTrace>();
  const auto app = TestApp(fixture, [weak = std::weak_ptr(fixture), trace] {
    UseApplicationTaskScope().Launch([weak, trace]() -> Task<void> {
      auto result = co_await OpenTransportAsync(std::make_unique<MemoryBackend>(trace, chunks));
      if (auto fixture = weak.lock()) fixture->session = std::move(result).Value();
    });
  });
  UiTest ui(app, {.viewport = {520, 320}});
  const auto cursor_painted = [&] { return ui.CaptureSnapshot().ToString().find("red=0.125") != std::string::npos; };
  Wait(ui, [&] { return HasText(ui, "prompt>"); }, "Display the byte-stream prompt");
  const auto paint = ui.CaptureSnapshot().ToString();
  Check(paint.find("red=0.980392") != std::string::npos, "Keep the theme background when overriding only the cursor");
  ui.Find(UiSelector::Key("terminal")).Tap();
  Check(cursor_painted(), "Paint the cursor when the terminal gains focus");
  Wait(ui, [&] { return trace->chunks_read == 2; }, "Receive the cursor hide sequence");
  Check(!cursor_painted(), "Hide the cursor without moving it");
  Wait(ui, [&] { return HasText(ui, "prompt> x"); }, "Receive output while the cursor is hidden");
  Check(!cursor_painted(), "Keep the cursor hidden when the peer moves it");
  Wait(ui, [&] { return trace->chunks_read == 4; }, "Receive the cursor show sequence");
  Check(cursor_painted(), "Restore the cursor without moving it");
}

struct FocusFixture {
  State<std::optional<TerminalSession>> session;
  State<bool> show_terminal;
  TerminalStyle style;
  TerminalOptions options;
  bool bind_external_with_modifier = false;
  bool pass_external_in_options = false;
  std::optional<ViewHandle> captured_handle;
  std::optional<DialogHandle> captured_dialog;
  std::function<void()> start;
};

std::weak_ptr<FocusFixture> active_focus_fixture;

[[huxerui::composable]]
View FocusContent(const std::shared_ptr<FocusFixture>& fixture) {
  const auto external_handle = UseViewHandle();
  const auto dialog = UseDialog();
  fixture->captured_handle = external_handle;
  fixture->captured_dialog = dialog;
  Lifecycle([fixture] {
    fixture->start();
    return [] {};
  });
  const bool show_terminal = fixture->show_terminal;
  const std::optional<TerminalSession> current = fixture->session;
  View body = Text("No terminal");
  if (show_terminal && current) {
    TerminalOptions opts = fixture->options;
    if (fixture->pass_external_in_options) opts.handle = external_handle;
    body = Terminal(*current, fixture->style, opts).Key("terminal").With(Grow());
    if (fixture->bind_external_with_modifier) body = std::move(body).With(external_handle);
  }
  return Column{
      Button("Other").Key("other"),
      std::move(body).With(Grow()),
  }.With(CrossAlign(CrossAxisAlignment::Stretch));
}

View FocusRoot() { return FocusContent(active_focus_fixture.lock()); }

Application FocusTestApp(std::shared_ptr<FocusFixture> fixture, std::function<void()> start) {
  fixture->start = std::move(start);
  return Application{
      FocusRoot,
      {.show_debug_overlay = false, .application_hooks = {[fixture](ApplicationContext&) {
        fixture->session = State<std::optional<TerminalSession>>{std::optional<TerminalSession>{}};
        fixture->show_terminal = State<bool>{true};
        active_focus_fixture = fixture;
      }}}
  };
}

void FocusAndViewHandle() {
  static constexpr std::array<std::string_view, 1> chunks_a{"\x1b[?1004hSESSION_A"};
  static constexpr std::array<std::string_view, 1> chunks_b{"\x1b[?1004hSESSION_B"};
  auto fixture = std::make_shared<FocusFixture>();
  fixture->bind_external_with_modifier = true;
  fixture->style.cursor = Color{0.125F, 0.375F, 0.625F, 1.0F};
  auto trace_a = std::make_shared<TransportTrace>();
  trace_a->keep_open = true;
  auto trace_b = std::make_shared<TransportTrace>();
  trace_b->keep_open = true;
  auto session_b = std::make_shared<std::optional<TerminalSession>>();

  const auto app = FocusTestApp(fixture, [weak = std::weak_ptr(fixture), trace_a, trace_b, session_b] {
    UseApplicationTaskScope().Launch([weak, trace_a, trace_b, session_b]() -> Task<void> {
      auto a = co_await OpenTransportAsync(std::make_unique<MemoryBackend>(trace_a, chunks_a));
      auto b = co_await OpenTransportAsync(std::make_unique<MemoryBackend>(trace_b, chunks_b));
      *session_b = std::move(b).Value();
      if (auto fixture = weak.lock()) fixture->session = std::move(a).Value();
    });
  });

  UiTest ui(app, {.viewport = {520, 320}});
  Wait(ui, [&] { return HasText(ui, "SESSION_A") && session_b->has_value(); }, "Mount terminal with external ViewHandle");
  const auto cursor_painted = [&] { return ui.CaptureSnapshot().ToString().find("red=0.125000") != std::string::npos; };
  const auto terminal_node = [&] { return ui.Find(UiSelector::Key("terminal")).One(); };

  Check(fixture->captured_handle.has_value(), "Capture external ViewHandle");
  Check(fixture->captured_handle->RequestFocus(false), "External ViewHandle.RequestFocus must succeed");
  ui.Pump();
  Check(terminal_node().focused && cursor_painted(), "External ViewHandle focuses terminal and paints cursor");
  Wait(ui, [&] { return trace_a->written.find("\x1b[I") != std::string::npos; }, "Focus-in reported to session A");

  // Blur to another button, then regain focus with Mouse click despite external .With(ViewHandle).
  ui.Find(UiSelector::Key("other")).Tap({.device_kind = PointerDeviceKind::Mouse});
  Check(!terminal_node().focused && !cursor_painted(), "Terminal loses focus when another button is clicked");
  const auto bounds = terminal_node().bounds;
  const Point center{bounds.x + bounds.width * 0.5F, bounds.y + bounds.height * 0.5F};
  ui.TapAt(center, {.device_kind = PointerDeviceKind::Mouse});
  Check(terminal_node().focused && cursor_painted() && ui.ActiveTextInput().has_value(),
        "Mouse click regains focus even when external ViewHandle is attached via .With()");

  // Blur again, then regain focus with Touch tap despite external .With(ViewHandle).
  ui.Find(UiSelector::Key("other")).Tap({.device_kind = PointerDeviceKind::Touch});
  Check(!terminal_node().focused && !cursor_painted(), "Terminal loses focus on touch tap outside");
  ui.TapAt(center, {.device_kind = PointerDeviceKind::Touch});
  Check(terminal_node().focused && cursor_painted() && ui.ActiveTextInput().has_value(),
        "Touch tap regains focus even when external ViewHandle is attached via .With()");

  // Switch session on the same mounted focused node: must sync focus-out to A, focus-in to B, and paint cursor.
  Wait(ui, [&] { return trace_b->chunks_read == 1; }, "Enable focus reporting on session B");
  const auto retained_a = fixture->session.Get();
  trace_a->written.clear();
  trace_b->written.clear();
  fixture->session = *session_b;
  ui.Pump();
  Check(terminal_node().focused && HasText(ui, "SESSION_B") && cursor_painted(),
        "Switching session while focused keeps focus and paints cursor");
  Wait(ui, [&] { return trace_a->written.find("\x1b[O") != std::string::npos; }, "Detached session A receives focus-out");
  Wait(ui, [&] { return trace_b->written.find("\x1b[I") != std::string::npos; }, "Attached session B receives focus-in");

  // Clean up open backends.
  trace_a->closed = true;
  trace_b->closed = true;
}

void AutoFocusAfterModalExit() {
  auto fixture = std::make_shared<FocusFixture>();
  fixture->options.auto_focus = true;
  fixture->pass_external_in_options = true;
  fixture->style.cursor = Color{0.125F, 0.375F, 0.625F, 1.0F};
  auto dialog_id = std::make_shared<LayerId>(0);

  const auto app = FocusTestApp(fixture, [weak = std::weak_ptr(fixture)] {
    if (auto fixture = weak.lock()) {
      fixture->show_terminal = false;
      fixture->session = CreateCommandSession({.prompt = "$ "}).Value();
    }
  });

  UiTest ui(app, {.viewport = {520, 320}});
  ui.Pump();
  Check(fixture->captured_dialog.has_value(), "Capture DialogHandle");

  // Open a modal dialog (which traps focus with an exit animation).
  *dialog_id = fixture->captured_dialog->Show([](DialogContext context) {
    return Column{
        Text("Modal Content"),
        Button("Close Modal").Key("close-modal").OnClick([context] { context.Dismiss(); }),
    };
  });
  ui.PumpAndSettle();
  Check(ui.Find(UiSelector::Key("close-modal")).Exists(), "Modal dialog is visible");

  // Dismiss the dialog and immediately mount Terminal with auto_focus = true while the dialog exits.
  Check(fixture->captured_dialog->Dismiss(*dialog_id), "Start dismissing modal dialog");
  fixture->show_terminal = true;
  ui.Pump();
  Check(ui.Find(UiSelector::Key("terminal")).Exists(), "Terminal mounted while modal is exiting");

  // Once the modal finishes its exit animation and releases trap_focus, auto_focus retries and acquires focus.
  ui.PumpAndSettle();
  const auto cursor_painted = [&] { return ui.CaptureSnapshot().ToString().find("red=0.125000") != std::string::npos; };
  Check(ui.Find(UiSelector::Key("terminal")).One().focused && cursor_painted() && ui.ActiveTextInput().has_value(),
        "Terminal auto_focus acquires focus after modal focus-trap exit animation completes");

  // External handle passed via TerminalOptions::handle also works after blurring.
  ui.Find(UiSelector::Key("other")).Tap({.device_kind = PointerDeviceKind::Mouse});
  Check(!ui.Find(UiSelector::Key("terminal")).One().focused, "Blur terminal to another button");
  Check(fixture->captured_handle->RequestFocus(false), "External handle in TerminalOptions::handle works");
  ui.Pump();
  Check(ui.Find(UiSelector::Key("terminal")).One().focused, "Terminal refocused via options.handle");

  // Opening a NEW modal dialog later must NOT have its focus stolen by Terminal.
  const LayerId second_dialog = fixture->captured_dialog->Show([](DialogContext context) {
    return Column{
        Text("Second Modal"),
        Button("Stay Focused").Key("second-modal-btn").OnClick([context] { context.Dismiss(); }),
    };
  });
  ui.PumpAndSettle();
  Check(!ui.Find(UiSelector::Key("terminal")).One().focused, "Terminal does not steal focus from a newly opened modal");
  Check(ui.Find(UiSelector::Key("second-modal-btn")).One().focused, "New modal retains focus");
  (void)fixture->captured_dialog->Dismiss(second_dialog);
  ui.PumpAndSettle();

  // Mounting a Terminal with auto_focus without an explicit handle also retries past a closing modal.
  fixture->show_terminal = false;
  fixture->pass_external_in_options = false;
  ui.Pump();
  const LayerId third_dialog = fixture->captured_dialog->Show([](DialogContext context) {
    return Button("Third Modal").Key("third-modal-btn").OnClick([context] { context.Dismiss(); });
  });
  ui.PumpAndSettle();
  Check(fixture->captured_dialog->Dismiss(third_dialog), "Dismiss third modal");
  fixture->show_terminal = true;
  ui.PumpAndSettle();
  Check(cursor_painted() && ui.ActiveTextInput().has_value(),
        "Terminal auto_focus without explicit handle acquires focus after modal exit");

  // Mounting a Terminal with auto_focus while a modal stays open settles cleanly without stealing focus.
  fixture->show_terminal = false;
  fixture->pass_external_in_options = true;
  ui.Pump();
  const LayerId persistent_dialog = fixture->captured_dialog->Show([](DialogContext context) {
    return Button("Persistent Modal").Key("persistent-modal-btn").OnClick([context] { context.Dismiss(); });
  });
  ui.PumpAndSettle();
  fixture->show_terminal = true;
  ui.PumpAndSettle();
  Check(!ui.Find(UiSelector::Key("terminal")).One().focused,
        "Terminal auto_focus never steals focus from a persistent open modal");
  Check(ui.Find(UiSelector::Key("persistent-modal-btn")).One().focused, "Persistent modal keeps focus");
  (void)fixture->captured_dialog->Dismiss(persistent_dialog);
  ui.PumpAndSettle();
}

struct SnapshotRect {
  Rect bounds;
  std::size_t position = 0;
};

std::vector<SnapshotRect> FindRectsByColor(
    const std::string& snapshot, std::string_view red, std::string_view green, std::string_view blue) {
  std::vector<SnapshotRect> rects;
  const auto parse_field = [&](std::size_t from, std::size_t limit, std::string_view key, float& out) -> bool {
    const auto pos = snapshot.find(key, from);
    if (pos == std::string::npos || pos >= limit) return false;
    const char* begin = snapshot.c_str() + pos + key.size();
    char* end = nullptr;
    out = std::strtof(begin, &end);
    return end != begin;
  };
  std::size_t search = 0;
  while (true) {
    const auto rect_pos = snapshot.find("rect {\n", search);
    if (rect_pos == std::string::npos) break;
    // Find matching closing brace for this rect block.
    int depth = 0;
    std::size_t cursor = rect_pos;
    std::size_t block_end = std::string::npos;
    for (; cursor < snapshot.size(); ++cursor) {
      if (snapshot[cursor] == '{') ++depth;
      else if (snapshot[cursor] == '}') {
        if (--depth == 0) {
          block_end = cursor;
          break;
        }
      }
    }
    if (block_end == std::string::npos) break;
    search = block_end + 1;
    const std::string_view block(snapshot.data() + rect_pos, block_end - rect_pos);
    if (block.find(red) == std::string_view::npos || block.find(green) == std::string_view::npos ||
        block.find(blue) == std::string_view::npos) {
      continue;
    }
    Rect r{};
    if (parse_field(rect_pos, block_end, "x=", r.x) && parse_field(rect_pos, block_end, "y=", r.y) &&
        parse_field(rect_pos, block_end, "width=", r.width) && parse_field(rect_pos, block_end, "height=", r.height)) {
      rects.push_back({r, rect_pos});
    }
  }
  return rects;
}

void BackgroundRunMergingAndSeams() {
  // Row 0: 9 blue cells immediately followed by 9 green cells (Oh My Posh style segments).
  // Rows 1-2: 2 consecutive rows of 9 red cells (multi-line highlighted block).
  static constexpr std::array<std::string_view, 1> chunks{
      "\x1b[44mSEGMENT_A\x1b[42mSEGMENT_B\x1b[0m\r\n"
      "\x1b[41mBLOCKROW1\x1b[0m\r\n"
      "\x1b[41mBLOCKROW2\x1b[0m"
  };
  auto fixture = std::make_shared<Fixture>();
  std::array<Color, 16> ansi{};
  for (auto& color : ansi) color = Color{0.5F, 0.5F, 0.5F, 1.0F};
  ansi[4] = Color{0.125F, 0.25F, 0.5F, 1.0F};   // blue
  ansi[2] = Color{0.25F, 0.625F, 0.375F, 1.0F}; // green
  ansi[1] = Color{0.75F, 0.125F, 0.25F, 1.0F};  // red
  fixture->style.ansi = ansi;

  auto trace = std::make_shared<TransportTrace>();
  trace->keep_open = true;
  const auto app = TestApp(fixture, [weak = std::weak_ptr(fixture), trace] {
    UseApplicationTaskScope().Launch([weak, trace]() -> Task<void> {
      auto result = co_await OpenTransportAsync(std::make_unique<MemoryBackend>(trace, chunks));
      if (auto fixture = weak.lock()) fixture->session = std::move(result).Value();
    });
  });

  UiTest ui(app, {.viewport = {520, 320}});
  Wait(ui, [&] { return HasText(ui, "BLOCKROW2"); }, "Render Oh My Posh segments and multi-line block");
  const std::string snapshot = ui.CaptureSnapshot().ToString();

  const auto blue_rects = FindRectsByColor(snapshot, "red=0.125000", "green=0.250000", "blue=0.500000");
  const auto green_rects = FindRectsByColor(snapshot, "red=0.250000", "green=0.625000", "blue=0.375000");
  const auto red_rects = FindRectsByColor(snapshot, "red=0.750000", "green=0.125000", "blue=0.250000");

  Check(blue_rects.size() == 1, "Merge 9 consecutive blue cells into a single horizontal background rect");
  Check(green_rects.size() == 1, "Merge 9 consecutive green cells into a single horizontal background rect");
  Check(red_rects.size() == 1, "Merge 2 consecutive rows of 9 red cells into a single vertical+horizontal rect");

  const Rect blue = blue_rects[0].bounds;
  const Rect green = green_rects[0].bounds;
  const Rect red = red_rects[0].bounds;

  // Adjacent opaque segments on the same row must have no gap (blue under-laps green, painted before green).
  Check(blue_rects[0].position < green_rects[0].position, "Left segment is painted before right segment");
  Check(blue.x + blue.width >= green.x, "No horizontal seam gap between adjacent opaque background segments");
  Check(blue.y == green.y, "Adjacent segments share exact row y");

  // Blue sits directly above opaque red on row 1, so it under-laps downward by 1 DIP while green does not bleed into empty row 1.
  const float row_height = green.height;
  Check(std::floor(row_height) == row_height, "Row height is integer-aligned");
  Check(blue.y + blue.height >= red.y && blue.height == row_height + 1.0F,
        "Upper opaque segment under-laps lower opaque row to eliminate vertical seam");
  Check(red.height == row_height * 2.0F, "Vertically merged 2-row block spans exactly 2 row heights");
  Check(std::floor(blue.x) == blue.x && std::floor(green.x) == green.x && std::floor(red.y) == red.y,
        "Background run edges are integer-aligned");

  // Background layer must be painted strictly before cell text glyphs.
  const auto first_text_pos = snapshot.find("text {\n");
  Check(first_text_pos != std::string::npos, "Cell text commands exist in snapshot");
  Check(blue_rects[0].position < first_text_pos && green_rects[0].position < first_text_pos &&
        red_rects[0].position < first_text_pos,
        "All merged cell backgrounds are painted in a separate pass before text glyphs");

  trace->closed = true;
}

// Reference implementation of Windows CommandLineToArgvW parsing rules for round-trip verification.
std::vector<std::wstring> ParseWindowsCommandLine(std::wstring_view command) {
  std::vector<std::wstring> argv;
  std::size_t i = 0;
  const std::size_t n = command.size();
  while (i < n && (command[i] == L' ' || command[i] == L'\t')) ++i;
  if (i == n) return argv;

  // Program name (argv[0]): quotes toggle quote mode without backslash escaping.
  {
    std::wstring arg0;
    bool in_quotes = false;
    while (i < n) {
      if (command[i] == L'"') {
        in_quotes = !in_quotes;
        ++i;
      } else if (!in_quotes && (command[i] == L' ' || command[i] == L'\t')) {
        break;
      } else {
        arg0.push_back(command[i++]);
      }
    }
    argv.push_back(std::move(arg0));
  }

  // Subsequent arguments follow standard MSVC / CommandLineToArgvW backslash+quote rules.
  while (i < n) {
    while (i < n && (command[i] == L' ' || command[i] == L'\t')) ++i;
    if (i == n) break;
    std::wstring arg;
    bool in_quotes = false;
    while (i < n) {
      if (!in_quotes && (command[i] == L' ' || command[i] == L'\t')) break;
      if (command[i] == L'\\') {
        std::size_t slashes = 0;
        while (i < n && command[i] == L'\\') { ++slashes; ++i; }
        if (i < n && command[i] == L'"') {
          arg.append(slashes / 2, L'\\');
          if (slashes % 2 == 1) {
            arg.push_back(L'"');
          } else {
            in_quotes = !in_quotes;
          }
          ++i;
        } else {
          arg.append(slashes, L'\\');
        }
      } else if (command[i] == L'"') {
        if (in_quotes && i + 1 < n && command[i + 1] == L'"') {
          arg.push_back(L'"');
          i += 2;
        } else {
          in_quotes = !in_quotes;
          ++i;
        }
      } else {
        arg.push_back(command[i++]);
      }
    }
    argv.push_back(std::move(arg));
  }
  return argv;
}

void WindowsCommandLineQuoting() {
  using huxerui::terminal::detail::BuildWindowsCommandLine;
  using huxerui::terminal::detail::QuoteWindowsArgument;

  // Plain switches and tokens must remain unquoted (required by wsl.exe HandleQuotes=false parser).
  Check(QuoteWindowsArgument(L"-d") == L"-d", "Do not quote plain switches like -d");
  Check(QuoteWindowsArgument(L"Ubuntu") == L"Ubuntu", "Do not quote plain tokens like Ubuntu");
  Check(QuoteWindowsArgument(L"C:\\Users\\name\\") == L"C:\\Users\\name\\",
        "Do not quote paths without whitespace or quotes");

  // Empty strings, whitespace, and double quotes must be quoted and escaped.
  Check(QuoteWindowsArgument(L"") == L"\"\"", "Quote empty argument");
  Check(QuoteWindowsArgument(L"two words") == L"\"two words\"", "Quote argument with space");
  Check(QuoteWindowsArgument(L"tab\tsep") == L"\"tab\tsep\"", "Quote argument with tab");
  Check(QuoteWindowsArgument(L"line1\nline2") == L"\"line1\nline2\"", "Quote argument with newline");
  Check(QuoteWindowsArgument(L"say \"hi\"") == L"\"say \\\"hi\\\"\"", "Escape embedded quotes");
  Check(QuoteWindowsArgument(L"C:\\Program Files\\") == L"\"C:\\Program Files\\\\\"",
        "Double trailing backslashes before closing quote");
  Check(QuoteWindowsArgument(L"a\\b c") == L"\"a\\b c\"",
        "Preserve single backslashes not preceding quotes");
  Check(QuoteWindowsArgument(L"a\\\"b") == L"\"a\\\\\\\"b\"",
        "Double backslashes immediately preceding embedded quotes");
  Check(QuoteWindowsArgument(L"a\\\\\"b") == L"\"a\\\\\\\\\\\"b\"",
        "Double even runs of backslashes preceding embedded quotes");

  // Full command-line construction for wsl.exe and PowerShell.
  {
    const std::vector<std::wstring> args{L"-d", L"Ubuntu", L"-u", L"root"};
    const auto cmd = BuildWindowsCommandLine(L"wsl.exe", args);
    Check(cmd == L"wsl.exe -d Ubuntu -u root", "Keep wsl.exe switches and distro name unquoted");
    const auto parsed = ParseWindowsCommandLine(cmd);
    Check(parsed == std::vector<std::wstring>{L"wsl.exe", L"-d", L"Ubuntu", L"-u", L"root"},
          "Round-trip wsl.exe command line");
  }
  {
    const std::vector<std::wstring> args{
        L"-d", L"Ubuntu", L"--", L"sh", L"-c", L"echo \"hello world\"", L"", L"C:\\Program Files\\", L"a\\\"b"
    };
    const auto cmd = BuildWindowsCommandLine(L"C:\\Program Files\\WSL\\wsl.exe", args);
    Check(cmd == L"\"C:\\Program Files\\WSL\\wsl.exe\" -d Ubuntu -- sh -c \"echo \\\"hello world\\\"\" \"\" "
                 L"\"C:\\Program Files\\\\\" \"a\\\\\\\"b\"",
          "Build minimal-quoted Windows command line with mixed arguments");
    std::vector<std::wstring> expected{L"C:\\Program Files\\WSL\\wsl.exe"};
    expected.insert(expected.end(), args.begin(), args.end());
    Check(ParseWindowsCommandLine(cmd) == expected, "Round-trip complex Windows command line");
  }
}

#if defined(_WIN32) || defined(__linux__)
void WaitForProcess(UiTest& ui, const std::function<bool()>& condition, const char* message) {
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (!condition()) {
    Check(std::chrono::steady_clock::now() < deadline, message);
    std::this_thread::sleep_for(8ms);
    ui.Pump(8ms);
  }
}

void Shell() {
  auto fixture = std::make_shared<Fixture>();
  auto failure = std::make_shared<std::optional<TerminalError>>();
  const auto app = TestApp(fixture, [weak_fixture = std::weak_ptr(fixture), failure] {
    UseApplicationTaskScope().Launch([weak_fixture, failure]() -> Task<void> {
#ifdef _WIN32
      TerminalShellOptions shell{.executable = "powershell.exe",
          .arguments = {"-NoLogo", "-NoProfile", "-Command",
                        "[Console]::WriteLine('READY'); $line=[Console]::ReadLine(); "
                        "[Console]::WriteLine('received ' + $line); exit 7"}};
#else
      TerminalShellOptions shell{.executable = "/bin/sh",
          .arguments = {"-c", "printf 'READY\\n'; read -r line; printf 'received %s\\n' \"$line\"; exit 7"}};
#endif
      auto result = co_await OpenShellAsync(std::move(shell));
      if (!result.Succeeded()) *failure = result.Error();
      else if (auto fixture = weak_fixture.lock()) fixture->session = std::move(result).Value();
    });
  });
  UiTest ui(app, {.viewport = {520, 320}});
  WaitForProcess(ui, [&] { return failure->has_value() || HasText(ui, "READY"); }, "Start platform shell");
  if (*failure) throw std::runtime_error(failure->value().message);
  ui.Find(UiSelector::Key("terminal")).Tap();
  Commit(ui, "hello");
  ui.PressKey(Key::Enter);
  WaitForProcess(ui, [&] { return fixture->session->value().Snapshot().status != TerminalStatus::Open &&
      fixture->session->value().Snapshot().status != TerminalStatus::Closing; }, "Wait for platform shell exit");
  const auto snapshot = fixture->session->value().Snapshot();
  Check(snapshot.status == TerminalStatus::Exited && snapshot.exit->code == 7, "Report platform shell exit code");
  Check(HasText(ui, "received hello"), "Drain output from the real shell");
}
#endif

} // namespace

int main() {
  try {
    try {
      Commands();
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("Commands: ") + error.what());
    }
    CopyScrollback();
    CursorVisibility();
    try {
      FocusAndViewHandle();
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("FocusAndViewHandle: ") + error.what());
    }
    try {
      AutoFocusAfterModalExit();
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("AutoFocusAfterModalExit: ") + error.what());
    }
    try {
      BackgroundRunMergingAndSeams();
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("BackgroundRunMergingAndSeams: ") + error.what());
    }
    try {
      WindowsCommandLineQuoting();
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("WindowsCommandLineQuoting: ") + error.what());
    }
    try {
      Transport();
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("Transport: ") + error.what());
    }
#if defined(_WIN32) || defined(__linux__)
    try {
      Shell();
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string("Shell: ") + error.what());
    }
#endif
    std::cout << "Terminal tests passed\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}
