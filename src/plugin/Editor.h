#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_extra/juce_gui_extra.h>
namespace nytera
{
class Processor;
class Editor final : public juce::AudioProcessorEditor, private juce::AsyncUpdater
{
public:
    explicit Editor(Processor&);
    ~Editor() override;
    void paint(juce::Graphics&) override;
    void resized() override;
    void parentHierarchyChanged() override;
    void visibilityChanged() override;
    void refresh(bool recovered);
private:
    static constexpr int headerHeight = 20;
    void attach();
    void applySize(uint32_t width, uint32_t height);
    void setDiagnostic(const juce::String&);
    void handleAsyncUpdate() override { refresh(false); }
    Processor& processor;
    juce::HWNDComponent nativeView;
    juce::String failure;
    juce::TextButton retry {"Retry bridge"};
    bool attached = false;
    // Wait until the host finishes applying the new DPI before resizing the native child.
    juce::NativeScaleFactorNotifier scaleChanges {this, [this](float) { if (attached) triggerAsyncUpdate(); }};
};
}
