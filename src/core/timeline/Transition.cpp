/*
 * Transition — display names for transition types.
 */

#include "Transition.h"

namespace rt {

const char* transitionTypeName(TransitionType t) noexcept
{
    switch (t) {
    case TransitionType::CrossDissolve:     return "Cross Dissolve";
    case TransitionType::FadeToBlack:       return "Fade To Black";
    case TransitionType::FadeFromBlack:     return "Fade From Black";
    case TransitionType::FadeToWhite:       return "Fade To White";
    case TransitionType::FadeFromWhite:     return "Fade From White";
    case TransitionType::WipeLeft:          return "Wipe Left";
    case TransitionType::WipeRight:         return "Wipe Right";
    case TransitionType::WipeUp:            return "Wipe Up";
    case TransitionType::WipeDown:          return "Wipe Down";
    case TransitionType::PushLeft:          return "Push Left";
    case TransitionType::PushRight:         return "Push Right";
    case TransitionType::PushUp:            return "Push Up";
    case TransitionType::PushDown:          return "Push Down";
    case TransitionType::DipToBlack:        return "Dip To Black";
    case TransitionType::DipToWhite:        return "Dip To White";
    case TransitionType::FilmDissolve:      return "Film Dissolve";
    case TransitionType::AdditiveDissolve:  return "Additive Dissolve";
    case TransitionType::BarnDoor:          return "Barn Door";
    case TransitionType::ClockWipe:         return "Clock Wipe";
    case TransitionType::RadialWipe:        return "Radial Wipe";
    case TransitionType::IrisRound:         return "Iris Round";
    case TransitionType::IrisDiamond:       return "Iris Diamond";
    case TransitionType::IrisCross:         return "Iris Cross";
    case TransitionType::DiagonalWipe:      return "Diagonal Wipe";
    case TransitionType::CheckerWipe:       return "Checker Wipe";
    case TransitionType::VenetianBlinds:    return "Venetian Blinds";
    case TransitionType::Inset:             return "Inset";
    case TransitionType::SlideLeft:         return "Slide Left";
    case TransitionType::SlideRight:        return "Slide Right";
    case TransitionType::SlideUp:           return "Slide Up";
    case TransitionType::SlideDown:         return "Slide Down";
    case TransitionType::Split:             return "Split";
    case TransitionType::CenterSplit:       return "Center Split";
    case TransitionType::Swap:              return "Swap";
    case TransitionType::Zoom:              return "Zoom";
    case TransitionType::CrossZoom:         return "Cross Zoom";
    case TransitionType::WhipPan:           return "Whip Pan";
    case TransitionType::RandomBlocks:      return "Random Blocks";
    case TransitionType::MorphCut:          return "Morph Cut";
    case TransitionType::GradientWipe:      return "Gradient Wipe";
    }
    return "Unknown";
}

} // namespace rt
