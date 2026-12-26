#include "Editor.h"
#include "Processor.h"
#include <windows.h>
namespace nytera
{
Editor::Editor(Processor& owner) : AudioProcessorEditor(owner), processor(owner)
{
    addAndMakeVisible(nativeView);
    addChildComponent(retry);
    retry.onClick = [this] { processor.retrySource(); };
    setSize(static_cast<int>(moduleBinding().editorSize.width), static_cast<int>(moduleBinding().editorSize.height) + headerHeight);
    setWantsKeyboardFocus(true);
}
Editor::~Editor()
{
    if (attached) processor.bridge().closeEditor();
    nativeView.setHWND(nullptr);
}
void Editor::paint(juce::Graphics& graphics)
{
    auto body = getLocalBounds();
    auto header = body.removeFromTop(headerHeight);
    graphics.setColour(juce::Colour(0xff1b1e22));
    graphics.fillRect(header);
    graphics.setColour(juce::Colour(0xff393e44));
    graphics.fillRect(header.removeFromBottom(1));
    header.reduce(7, 0);
    const auto& binding = moduleBinding();
    auto pid = processor.bridge().processId();
    auto details = juce::String(binding.architecture == Architecture::x86 ? "x86" : "x64");
    if (header.getWidth() >= 300)
        details += binding.shareArchitecture ? "   Shared" : binding.shareBridge ? "   Per plugin" : "   Isolated";
    details += pid && failure.isEmpty() ? "   PID " + juce::String(pid) : "   Offline";
    auto title = header.removeFromLeft(juce::jmin(133, header.getWidth() / 2));
    graphics.setFont(juce::FontOptions(12.0f));
    graphics.setColour(juce::Colour(0xffe1e7ed));
    graphics.drawFittedText(title.getWidth() >= 100 ? "NyteraBridge v" NYTERA_VERSION : "v" NYTERA_VERSION,
                            title, juce::Justification::centredLeft, 1);
    graphics.setColour(juce::Colour(0xffb2c4ce));
    graphics.drawFittedText(details, header, juce::Justification::centredRight, 1);
    if (failure.isEmpty()) return;
    graphics.setColour(juce::Colour(0xff202124));
    graphics.fillRect(body);
    graphics.setColour(juce::Colours::white);
    graphics.drawFittedText(failure, body.reduced(20).withTrimmedBottom(45), juce::Justification::centred, 8);
}
void Editor::resized()
{
    nativeView.setBounds(getLocalBounds().withTrimmedTop(headerHeight));
    retry.setBounds(getWidth() / 2 - 85, getHeight() - 45, 170, 28);
}
void Editor::parentHierarchyChanged() { attach(); }
void Editor::visibilityChanged() { if (isShowing()) attach(); }
void Editor::applySize(uint32_t width, uint32_t height)
{
    auto* peer = getPeer();
    double scale = peer ? peer->getPlatformScaleFactor() : 1.0;
    setSize(juce::roundToInt(width / scale), juce::roundToInt(height / scale) + headerHeight);
    nativeView.updateHWNDBounds();
}
void Editor::attach()
{
    if (attached || !getPeer() || !isShowing()) return;
    auto start = processor.ensureStarted();
    if (auto* error = std::get_if<Failure>(&start)) { setDiagnostic(juce::String::fromUTF8(error->message.c_str())); return; }
    HWND window = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
        0, headerHeight, nativeView.getWidth(), nativeView.getHeight(), static_cast<HWND>(getPeer()->getNativeHandle()), nullptr, currentModule(), nullptr);
    if (!window) { setDiagnostic("Cannot create host editor container"); return; }
    nativeView.setHWND(window);
    auto opened = processor.bridge().openEditor(reinterpret_cast<uint64_t>(window), static_cast<float>(getPeer()->getPlatformScaleFactor()));
    if (auto* error = std::get_if<Failure>(&opened))
    {
        nativeView.setHWND(nullptr);
        setDiagnostic(juce::String::fromUTF8(error->message.c_str()));
        return;
    }
    attached = true;
    setDiagnostic({});
    repaint(0, 0, getWidth(), headerHeight);
    auto size = processor.bridge().editorSize();
    applySize(size.width, size.height);
}
void Editor::setDiagnostic(const juce::String& message)
{
    if (message == failure) return;
    failure = message;
    nativeView.setVisible(failure.isEmpty());
    retry.setVisible(failure.isNotEmpty());
    repaint();
}
void Editor::refresh(bool recovered)
{
    if (recovered)
    {
        // Create native children on the host UI thread after the worker restores audio.
        attached = false;
        nativeView.setHWND(nullptr);
        setDiagnostic({});
        attach();
        return;
    }
    else if (auto diagnostic = processor.diagnostic(); attached || diagnostic.isNotEmpty())
        setDiagnostic(diagnostic);
    if (!attached) return;
    auto size = processor.bridge().editorSize();
    applySize(size.width, size.height);
}
}
