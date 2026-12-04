"""Compile production dialogue selection handlers against minimal UI mocks.

The native formatting tests cover the actual typesetter and link hit testing;
these fixtures exercise input routing, script dispatch and callback ordering.
"""
import argparse
import hashlib
import json
import pathlib
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--compiler', default='g++', help='C++ compiler; g++ or MSVC cl')
parser.add_argument('--output', type=pathlib.Path, help='Write a JSON test receipt after both fixtures pass')
args = parser.parse_args()

source_path = pathlib.Path('apps/openmw/mwgui/dialogue.cpp')
source = source_path.read_text(encoding='utf-8')
start = source.index('    bool DialogueWindow::onChoiceKeyPress(')
end = source.index('    void DialogueWindow::onChoiceActivated(', start)
method = source[start:end]
selection_end = source.index('    void DialogueWindow::onGoodbyeActivated(', end)
selection_method = source[end:selection_end]
constructor_start = source.index('    PlayerReply::PlayerReply(')
constructor_end = source.index('    void PlayerReply::write(', constructor_start)
reply_constructor = source[constructor_start:constructor_end]
mouse_start = source.index('    void Choice::activated()')
mouse_end = source.index('    void Topic::activated()', mouse_start)
mouse_method = source[mouse_start:mouse_end]
fixture = r'''
#include <cassert>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>
namespace MyGUI {
struct KeyCode {
enum Enum { One, Two, Three, Four, Five, Six, Seven, Eight, Nine, Zero,
Numpad1, Numpad2, Numpad3, Numpad4, Numpad5, Numpad6, Numpad7, Numpad8, Numpad9, Numpad0, Space };
Enum value;
KeyCode(Enum v): value(v) {}
Enum getValue() const { return value; }
};
}
namespace ESM { struct RefId { static int stringRefId(const char*) { return 0; } }; }
using Choices = std::vector<std::pair<std::string, int>>;
struct Manager {
    Choices choices;
    bool goodbye = false;
    const Choices& getChoices() const { return choices; }
    bool isGoodbye() const { return goodbye; }
};
struct Windows { int sounds = 0; void playSound(int) { ++sounds; } };
namespace MWBase { struct Environment {
    Manager manager; Windows windows;
    static Environment& get() { static Environment e; return e; }
    struct NotNull { Manager* p; Manager* operator->() const { return p; } };
    NotNull getDialogueManager() { return {&manager}; }
    Windows* getWindowManager() { return &windows; }
}; }
struct DialogueWindow {
    struct Ptr { bool empty = false; bool isEmpty() const { return empty; } } mPtr;
    bool visible = true, mGoodbye = false;
    Choices mChoices;
    int answer = -1, calls = 0, goodbyes = 0;
    void onGoodbyeActivated() { ++goodbyes; }
    bool isVisible() const { return visible; }
    void onChoiceActivated(size_t index) { answer = mChoices.at(index).second; ++calls; }
    bool onChoiceKeyPress(MyGUI::KeyCode, bool);
};
'''
checks = r'''
int main() {
    using K = MyGUI::KeyCode;
    auto& env = MWBase::Environment::get();
    DialogueWindow d;
    for (int i = 0; i < 11; ++i) d.mChoices.emplace_back("answer", 100 + i * 7);
    env.manager.choices = d.mChoices;
    const K::Enum row[] = {K::One,K::Two,K::Three,K::Four,K::Five,K::Six,K::Seven,K::Eight,K::Nine,K::Zero};
    const K::Enum pad[] = {K::Numpad1,K::Numpad2,K::Numpad3,K::Numpad4,K::Numpad5,K::Numpad6,K::Numpad7,K::Numpad8,K::Numpad9,K::Numpad0};
    for (int i = 0; i < 10; ++i) {
        assert(d.onChoiceKeyPress(row[i], false) && d.answer == 100 + i * 7);
        assert(d.onChoiceKeyPress(pad[i], false) && d.answer == 100 + i * 7);
    }
    assert(d.calls == 20 && env.windows.sounds == 20);
    assert(!d.onChoiceKeyPress(K::Space, false));
    assert(d.onChoiceKeyPress(K::One, true) && d.calls == 20);
    // A held key must not select a response in a newly opened choice set.
    d.mChoices = {{"next", 567}}; env.manager.choices = d.mChoices;
    assert(d.onChoiceKeyPress(K::One, true) && d.calls == 20);
    assert(d.onChoiceKeyPress(K::Two, false) && d.calls == 20);
    env.manager.choices = {{"not yet displayed", 987}};
    assert(d.onChoiceKeyPress(K::One, false) && d.calls == 20);
    env.manager.choices = d.mChoices;
    env.manager.goodbye = true;
    assert(d.onChoiceKeyPress(K::One, false) && d.calls == 20);
    env.manager.goodbye = false;
    d.mGoodbye = true; assert(d.onChoiceKeyPress(K::One, false) && d.goodbyes == 0); d.mGoodbye = false;
    d.visible = false; assert(!d.onChoiceKeyPress(K::One, false)); d.visible = true;
    d.mPtr.empty = true; assert(!d.onChoiceKeyPress(K::One, false)); d.mPtr.empty = false;
    assert(d.onChoiceKeyPress(K::One, false) && d.answer == 567 && d.calls == 21);
    d.mChoices.clear(); assert(!d.onChoiceKeyPress(K::One, false));
    env.manager.choices.clear();
    // Forced Goodbye with no scripted responses: 1 closes normally.
    d.mGoodbye = true; env.manager.goodbye = true;
    assert(d.onChoiceKeyPress(K::Two, false) && d.goodbyes == 0);
    assert(d.onChoiceKeyPress(K::One, true) && d.goodbyes == 0);
    assert(d.onChoiceKeyPress(K::One, false) && d.goodbyes == 1);
    assert(d.onChoiceKeyPress(K::Numpad1, false) && d.goodbyes == 2);
    env.manager.goodbye = false;
    assert(d.onChoiceKeyPress(K::One, false) && d.goodbyes == 2);
    env.manager.goodbye = true;
    d.mChoices = {{"old response", 42}}; env.manager.choices = d.mChoices;
    assert(d.onChoiceKeyPress(K::One, false) && d.goodbyes == 2);
    assert(d.onChoiceKeyPress(K::Two, false) && d.goodbyes == 3);
    assert(d.calls == 21); // Goodbye never invokes the script-answer path.
}
'''

selection_fixture = r'''
#include <cassert>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
namespace MyGUI {
struct KeyCode {
enum Enum { One, Two, Three, Four, Five, Six, Seven, Eight, Nine, Zero,
Numpad1, Numpad2, Numpad3, Numpad4, Numpad5, Numpad6, Numpad7, Numpad8, Numpad9, Numpad0, Space };
Enum value;
KeyCode(Enum v): value(v) {}
Enum getValue() const { return value; }
};
}
namespace ESM { struct RefId { static int stringRefId(const char*) { return 0; } }; }
namespace Diagnostics {
inline bool enabled() { return false; }
struct Scope { Scope(const char*, const std::string&, const char*) {} };
}
namespace Settings {
struct Gui { bool mDialogueKeepSelectedReplies = true; };
inline Gui& gui() { static Gui value; return value; }
}
struct Callback {};
using Choices = std::vector<std::pair<std::string, int>>;
struct Manager {
    Choices choices;
    bool goodbye = false;
    int calls = 0;
    int answer = 0;
    std::function<void(int, Callback*)> onAnswer;
    const Choices& getChoices() const { return choices; }
    bool isGoodbye() const { return goodbye; }
    void questionAnswered(int id, Callback* callback) {
        ++calls;
        answer = id;
        if (onAnswer) onAnswer(id, callback);
    }
};
struct Windows { int sounds = 0; void playSound(int) { ++sounds; } };
namespace MWBase { struct Environment {
    Manager manager; Windows windows;
    static Environment& get() { static Environment e; return e; }
    struct NotNull { Manager* p; Manager* operator->() const { return p; } };
    NotNull getDialogueManager() { return {&manager}; }
    Windows* getWindowManager() { return &windows; }
}; }
struct DialogueText {
    virtual ~DialogueText() = default;
    std::string mText;
};
struct PlayerReply : DialogueText { explicit PlayerReply(std::string_view); };
struct Choice {
    size_t mChoiceIndex;
    std::function<void(size_t)> eventChoiceActivated;
    void activated();
};
struct DialogueWindow {
    struct Ptr {
        struct RefId { std::string serializeText() const { return "speaker"; } };
        struct CellRef { RefId getRefId() const { return {}; } };
        bool empty = false;
        bool isEmpty() const { return empty; }
        CellRef getCellRef() const { return {}; }
    } mPtr;
    bool visible = true, mGoodbye = false, mTextColoursDirty = false;
    Choices mChoices;
    std::vector<std::unique_ptr<DialogueText>> mHistoryContents;
    std::unique_ptr<Callback> mCallback = std::make_unique<Callback>();
    int goodbyes = 0, redraws = 0, topicUpdates = 0;
    bool isVisible() const { return visible; }
    void onGoodbyeActivated() { ++goodbyes; }
    void updateTopics() { ++topicUpdates; }
    void updateHistory() { ++redraws; mTextColoursDirty = false; }
    void appendNpcResponse(std::string_view text) {
        auto response = std::make_unique<DialogueText>();
        response->mText = text;
        mHistoryContents.push_back(std::move(response));
    }
    void onChoiceActivated(size_t index);
    bool onChoiceKeyPress(MyGUI::KeyCode, bool);
};
'''

selection_checks = r'''
int main() {
    using K = MyGUI::KeyCode;
    auto& env = MWBase::Environment::get();
    auto& manager = env.manager;
    {
        // Numeric selection resolves the displayed index even when two visible
        // responses use the same script ID. The copy must precede callbacks.
        DialogueWindow d;
        const std::string selected = "Île de Tel — I choose the second answer.";
        d.mChoices = {{"First answer", -17}, {selected, -17}};
        manager.choices = d.mChoices;
        d.appendNpcResponse("NPC question");
        manager.onAnswer = [&](int id, Callback* callback) {
            assert(id == -17 && callback == d.mCallback.get());
            assert(d.mHistoryContents.size() == 2);
            assert(dynamic_cast<PlayerReply*>(d.mHistoryContents[1].get()));
            assert(d.mHistoryContents[1]->mText == selected);
            // Mimic a synchronous callback replacing both the choice snapshot
            // and live choices, then appending/rendering the NPC response.
            manager.choices = {{"Next question", 2307}};
            d.mChoices = manager.choices;
            d.mChoices.shrink_to_fit();
            d.appendNpcResponse("NPC response");
            d.updateHistory();
        };
        assert(d.onChoiceKeyPress(K::Numpad2, false));
        assert(manager.calls == 1 && manager.answer == -17);
        assert(d.mHistoryContents.size() == 3);
        assert(d.mHistoryContents[0]->mText == "NPC question");
        assert(d.mHistoryContents[1]->mText == selected);
        assert(d.mHistoryContents[2]->mText == "NPC response");
        assert(d.redraws == 1 && d.topicUpdates == 1 && !d.mTextColoursDirty);
        // Holding the key cannot record or execute the next displayed answer.
        assert(d.onChoiceKeyPress(K::Numpad1, true));
        assert(manager.calls == 1 && d.mHistoryContents.size() == 3);
    }
    manager = Manager{};
    {
        // Execute the production mouse-link callback and common handler. A
        // script with no response/topic changes still exposes the selected text.
        DialogueWindow d;
        d.mChoices = {{"Do nothing", 41}, {"Take the southern road", 907}};
        manager.choices = d.mChoices;
        manager.onAnswer = [&](int id, Callback*) {
            assert(id == 907);
            assert(d.mHistoryContents.size() == 1);
            assert(d.mHistoryContents[0]->mText == "Take the southern road");
            manager.choices.clear();
            d.mChoices.clear();
            d.mChoices.shrink_to_fit();
        };
        Choice link{1, [&](size_t index) { d.onChoiceActivated(index); }};
        const int oldSounds = env.windows.sounds;
        link.activated();
        assert(env.windows.sounds == oldSounds + 1);
        assert(manager.calls == 1 && manager.answer == 907);
        assert(d.mHistoryContents.size() == 1);
        assert(d.mHistoryContents[0]->mText == "Take the southern road");
        assert(d.redraws == 1 && d.topicUpdates == 1 && !d.mTextColoursDirty);
        // A now-stale click cannot append or dispatch a second time.
        link.activated();
        assert(manager.calls == 1 && d.mHistoryContents.size() == 1);
    }
    manager = Manager{};
    {
        DialogueWindow d;
        Settings::gui().mDialogueKeepSelectedReplies = false;
        d.mChoices = {{"Do not retain this", 42}};
        manager.choices = d.mChoices;
        d.appendNpcResponse("Existing NPC question");
        manager.onAnswer = [&](int id, Callback*) {
            assert(id == 42);
            assert(d.mHistoryContents.size() == 1);
            d.appendNpcResponse("NPC response still executes");
            d.updateHistory();
        };
        d.onChoiceActivated(0);
        assert(manager.calls == 1 && manager.answer == 42);
        assert(d.mHistoryContents.size() == 2);
        assert(d.mHistoryContents[0]->mText == "Existing NPC question");
        assert(d.mHistoryContents[1]->mText == "NPC response still executes");
        assert(d.redraws == 1 && d.topicUpdates == 1);
        Settings::gui().mDialogueKeepSelectedReplies = true;
    }
    manager = Manager{};
    {
        // All direct input routes share these stale/invalid-selection checks.
        DialogueWindow d;
        d.mChoices = {{"Visible reply", 60}};
        manager.choices = d.mChoices;
        const auto rejected = [&] {
            d.onChoiceActivated(0);
            assert(manager.calls == 0 && d.goodbyes == 0);
            assert(d.mHistoryContents.empty() && d.redraws == 0 && d.topicUpdates == 0);
        };
        d.visible = false; rejected(); d.visible = true;
        d.mPtr.empty = true; rejected(); d.mPtr.empty = false;
        manager.choices = {{"Visible reply", 99}}; rejected();
        manager.choices = {{"Not yet displayed", 60}}; rejected();
        manager.choices = d.mChoices;
        manager.goodbye = true; rejected(); manager.goodbye = false;
        d.mGoodbye = true; rejected(); d.mGoodbye = false;
        d.onChoiceActivated(1);
        d.onChoiceActivated(static_cast<size_t>(-1));
        assert(manager.calls == 0 && d.mHistoryContents.empty() && d.redraws == 0);
        // Preserve the existing displayed Goodbye path without treating it as
        // player speech or invoking a script answer.
        manager.goodbye = true;
        d.mGoodbye = true;
        d.onChoiceActivated(0);
        assert(d.goodbyes == 1 && manager.calls == 0 && d.mHistoryContents.empty());
    }
}
'''

is_msvc = pathlib.Path(args.compiler).name.lower() in {'cl', 'cl.exe'}
fixtures = {
    'dialogue_keys': fixture + method + checks,
    'dialogue_selection_history': selection_fixture + reply_constructor + mouse_method
        + method + selection_method + selection_checks,
}
with tempfile.TemporaryDirectory() as directory:
    path = pathlib.Path(directory)
    for name, contents in fixtures.items():
        cpp = path / (name + '.cpp')
        executable = path / (name + ('.exe' if is_msvc else ''))
        cpp.write_text(contents, encoding='utf-8')
        if is_msvc:
            command = [args.compiler, '/nologo', '/std:c++20', '/EHsc', '/utf-8', '/W4', '/WX',
                       str(cpp), '/Fe:' + str(executable), '/Fo:' + str(path / (name + '.obj'))]
        else:
            command = [args.compiler, '-std=c++20', '-Wall', '-Wextra', '-Werror', str(cpp), '-o', str(executable)]
        subprocess.run(command, check=True, cwd=path)
        subprocess.run([str(executable)], check=True, cwd=path)

receipt = {
    'status': 'passed',
    'compiler': args.compiler,
    'source': source_path.as_posix(),
    'source_sha256': hashlib.sha256(source_path.read_bytes()).hexdigest(),
    'fixtures': [{'name': name, 'status': 'passed'} for name in fixtures],
    'coverage': [
        'both digit rows and tenth response',
        'nonsequential and duplicate script IDs',
        'held keys and newly opened choices',
        'stale text, IDs, Goodbye state and repeated clicks',
        'bounds, hidden window and missing actor',
        'explicit Goodbye without script-answer dispatch',
        'production mouse callback and numeric callback routing',
        'owned localized reply copied before synchronous NPC callback',
        'disabled capture preserves NPC response behavior',
        'no-response selection redraws exactly once',
    ],
}
if args.output:
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
print('PASS: production dialogue keys and selection history; '
      'input routes, script IDs, ordering, copy lifetime, opt-out, redraw, stale choices and Goodbye')
