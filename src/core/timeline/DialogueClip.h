#pragma once
#include "timeline/AudioClip.h"

// Keep the engine's AudioClip ABI intact. Only Studio's linked performances
// and tagged project reader need the optional dialogue identity.
namespace studio2 {
class DialogueClip final : public rt::AudioClip {
public:
    using AudioClip::AudioClip;
    std::string dialogueKey;
protected:
    std::unique_ptr<rt::Clip> createEmpty() const override {
        return std::make_unique<DialogueClip>();
    }
    void copyOwnStateFrom(const rt::Clip &src, rt::CloneMode mode) override {
        AudioClip::copyOwnStateFrom(src,mode);
        if(auto p=dynamic_cast<const DialogueClip*>(&src)) dialogueKey=p->dialogueKey;
        else dialogueKey.clear();
    }
};
}
