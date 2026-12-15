/*
 * test_effects.cpp — Tests for Step 22: Effects System
 *
 * Tests Effect base class, EffectStack, all built-in effects,
 * EffectCommands (undo/redo), factory, evaluation, and cloning.
 */

#include <gtest/gtest.h>

#include "effects/Effect.h"
#include "effects/EffectStack.h"
#include "effects/Echo.h"
#include "Constants.h"
#include "effects/ColorCorrect.h"
#include "effects/Blur.h"
#include "effects/Sharpen.h"
#include "effects/Glow.h"
#include "effects/ChromaKey.h"
#include "effects/Transform2D.h"
#include "effects/Tint.h"
#include "effects/ColorGrading.h"
#include "effects/LUT.h"
#include "effects/EffectRegistry.h"
#include "effects/BeatEffects.h"
#include "project/Project.h"
#include "project/ProjectSerializer.h"
#include "timeline/Timeline.h"
#include "timeline/Track.h"
#include "timeline/VideoClip.h"
#include "command/CommandStack.h"

#include <algorithm>
#include "command/commands/EffectCommands.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>

using namespace rt;

// ═══════════════════════════════════════════════════════════════════════════
//  Effect base class tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(EffectTest, ColorCorrectConstruction)
{
    ColorCorrect fx;
    EXPECT_EQ(fx.effectType(), EffectType::ColorCorrect);
    EXPECT_STREQ(fx.name(), "Color Correct");
    EXPECT_TRUE(fx.isEnabled());
    EXPECT_EQ(fx.paramCount(), 9u); // brightness, contrast, saturation, hue, temp, tint, gamma, gain, lift
}

TEST(EffectTest, BlurConstruction)
{
    Blur fx;
    EXPECT_EQ(fx.effectType(), EffectType::Blur);
    EXPECT_STREQ(fx.name(), "Gaussian Blur");
    EXPECT_EQ(fx.paramCount(), Blur::ParamCount);
}

TEST(EffectTest, SharpenConstruction)
{
    Sharpen fx;
    EXPECT_EQ(fx.effectType(), EffectType::Sharpen);
    EXPECT_STREQ(fx.name(), "Sharpen");
    EXPECT_EQ(fx.paramCount(), 3u); // amount, radius, threshold
}

TEST(EffectTest, GlowConstruction)
{
    Glow fx;
    EXPECT_EQ(fx.effectType(), EffectType::Glow);
    EXPECT_STREQ(fx.name(), "Glow");
    EXPECT_EQ(fx.paramCount(), 3u); // threshold, intensity, radius
}

TEST(EffectTest, ChromaKeyConstruction)
{
    ChromaKey fx;
    EXPECT_EQ(fx.effectType(), EffectType::ChromaKey);
    EXPECT_STREQ(fx.name(), "Ultra Key");
    EXPECT_EQ(fx.paramCount(), 21u);
}

TEST(EffectTest, Transform2DConstruction)
{
    Transform2D fx;
    EXPECT_EQ(fx.effectType(), EffectType::Transform2D);
    EXPECT_STREQ(fx.name(), "Transform 2D");
    EXPECT_EQ(fx.paramCount(), 6u); // offsetX, offsetY, scale, rotation, anchorX, anchorY
}

TEST(EffectTest, TintConstructionAndPremiereDefaults)
{
    Tint fx;
    EXPECT_EQ(fx.effectType(), EffectType::Tint);
    EXPECT_STREQ(fx.name(), "Tint");
    ASSERT_EQ(fx.paramCount(), Tint::ParamCount);
    EXPECT_FLOAT_EQ(fx.evalParam(Tint::MapBlackR, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Tint::MapBlackG, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Tint::MapBlackB, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Tint::MapWhiteR, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Tint::MapWhiteG, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Tint::MapWhiteB, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Tint::AmountToTint, 0), 100.0f);
}

TEST(EffectTest, EnableDisable)
{
    ColorCorrect fx;
    EXPECT_TRUE(fx.isEnabled());
    fx.setEnabled(false);
    EXPECT_FALSE(fx.isEnabled());
    fx.setEnabled(true);
    EXPECT_TRUE(fx.isEnabled());
}

TEST(EffectTest, UniqueId)
{
    ColorCorrect a;
    Blur b;
    Sharpen c;
    EXPECT_NE(a.id(), b.id());
    EXPECT_NE(b.id(), c.id());
    EXPECT_NE(a.id(), c.id());
}

TEST(EffectTest, ParamDefaults)
{
    ColorCorrect fx;
    // brightness default = 0
    EXPECT_FLOAT_EQ(fx.evalParam(ColorCorrect::Brightness, 0), 0.0f);
    // contrast default = 1
    EXPECT_FLOAT_EQ(fx.evalParam(ColorCorrect::Contrast, 0), 1.0f);
    // saturation default = 1
    EXPECT_FLOAT_EQ(fx.evalParam(ColorCorrect::Saturation, 0), 1.0f);
}

TEST(EffectTest, ParamMinMax)
{
    ColorCorrect fx;
    EXPECT_FLOAT_EQ(fx.param(ColorCorrect::Brightness).minVal, -1.0f);
    EXPECT_FLOAT_EQ(fx.param(ColorCorrect::Brightness).maxVal, 1.0f);
    EXPECT_FLOAT_EQ(fx.param(ColorCorrect::Contrast).minVal, 0.0f);
    EXPECT_FLOAT_EQ(fx.param(ColorCorrect::Contrast).maxVal, 3.0f);
}

TEST(EffectTest, ParamName)
{
    Blur fx;
    EXPECT_EQ(fx.param(Blur::Radius).name, "Radius");
    EXPECT_EQ(fx.param(Blur::RepeatEdgePixels).name, "Repeat Edge Pixels");
    // Sigma is derived inside the shader as radius / 3.0 — no longer a param.
}

TEST(EffectTest, FindParamByName)
{
    ColorCorrect fx;
    auto* p = fx.findParam("Brightness");
    ASSERT_NE(p, nullptr);
    EXPECT_FLOAT_EQ(p->track.evaluate(0), 0.0f);

    auto* missing = fx.findParam("NonExistent");
    EXPECT_EQ(missing, nullptr);
}

TEST(EffectTest, FindParamConst)
{
    const ColorCorrect fx;
    auto* p = fx.findParam("Contrast");
    ASSERT_NE(p, nullptr);
    EXPECT_FLOAT_EQ(p->track.evaluate(0), 1.0f);
}

TEST(EffectTest, EvalAllParams)
{
    Blur fx;
    auto vals = fx.evalAllParams(0);
    ASSERT_EQ(vals.size(), Blur::ParamCount);
    EXPECT_FLOAT_EQ(vals[0], 15.0f);  // radius default
    EXPECT_FLOAT_EQ(vals[1], 1.0f);   // repeat edge pixels default
}

TEST(EffectTest, KeyframeableParam)
{
    ColorCorrect fx;
    fx.param(ColorCorrect::Brightness).track.addKeyframe(0, 0.0f);
    fx.param(ColorCorrect::Brightness).track.addKeyframe(48000, 0.5f);

    EXPECT_FLOAT_EQ(fx.evalParam(ColorCorrect::Brightness, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ColorCorrect::Brightness, 48000), 0.5f);
    // Midpoint should interpolate
    float mid = fx.evalParam(ColorCorrect::Brightness, 24000);
    EXPECT_GT(mid, 0.0f);
    EXPECT_LT(mid, 0.5f);
}

TEST(EffectTest, CloneColorCorrect)
{
    ColorCorrect fx;
    fx.setEnabled(false);
    fx.param(ColorCorrect::Brightness).track.addKeyframe(0, 0.3f);

    auto cloned = fx.clone();
    ASSERT_NE(cloned, nullptr);
    EXPECT_EQ(cloned->effectType(), EffectType::ColorCorrect);
    EXPECT_FALSE(cloned->isEnabled());
    EXPECT_FLOAT_EQ(cloned->evalParam(ColorCorrect::Brightness, 0), 0.3f);
    // Clone has different ID
    EXPECT_NE(cloned->id(), fx.id());
}

TEST(EffectTest, CloneBlur)
{
    Blur fx;
    fx.param(Blur::Radius).track.addKeyframe(0, 10.0f);
    auto cloned = fx.clone();
    EXPECT_EQ(cloned->effectType(), EffectType::Blur);
    EXPECT_FLOAT_EQ(cloned->evalParam(Blur::Radius, 0), 10.0f);
}

TEST(EffectTest, CloneSharpen)
{
    Sharpen fx;
    auto cloned = fx.clone();
    EXPECT_EQ(cloned->effectType(), EffectType::Sharpen);
    EXPECT_EQ(cloned->paramCount(), 3u);
}

TEST(EffectTest, CloneGlow)
{
    Glow fx;
    auto cloned = fx.clone();
    EXPECT_EQ(cloned->effectType(), EffectType::Glow);
}

TEST(EffectTest, CloneChromaKey)
{
    ChromaKey fx;
    auto cloned = fx.clone();
    EXPECT_EQ(cloned->effectType(), EffectType::ChromaKey);
    EXPECT_EQ(cloned->paramCount(), 21u);
}

TEST(EffectTest, CloneTransform2D)
{
    Transform2D fx;
    auto cloned = fx.clone();
    EXPECT_EQ(cloned->effectType(), EffectType::Transform2D);
}

TEST(EffectTest, CloneTintPreservesMappedColorsAndAmount)
{
    Tint fx;
    fx.param(Tint::MapBlackR).track.setDefaultValue(0.25f);
    fx.param(Tint::MapWhiteB).track.setDefaultValue(0.75f);
    fx.param(Tint::AmountToTint).track.setDefaultValue(40.0f);

    auto cloned = fx.clone();
    ASSERT_NE(cloned, nullptr);
    EXPECT_EQ(cloned->effectType(), EffectType::Tint);
    EXPECT_FLOAT_EQ(cloned->evalParam(Tint::MapBlackR, 0), 0.25f);
    EXPECT_FLOAT_EQ(cloned->evalParam(Tint::MapWhiteB, 0), 0.75f);
    EXPECT_FLOAT_EQ(cloned->evalParam(Tint::AmountToTint, 0), 40.0f);
}

TEST(EffectTest, ColorGradingStateAndGpuPassesCoverAllSections)
{
    auto grading = std::make_unique<ColorGrading>();
    grading->setBasicEnabled(false);
    grading->setWheelsEnabled(false);
    grading->param(ColorGrading::Temperature).track.setDefaultValue(75.0f);
    grading->param(ColorGrading::Saturation).track.setDefaultValue(25.0f);
    grading->param(ColorGrading::Sharpen).track.setDefaultValue(40.0f);

    ColorGrading::CurveLUT red = grading->curveLUT(ColorGrading::CurveRed);
    red[51] = 0.35f;
    grading->setCurveLUT(ColorGrading::CurveRed, red);

    ColorGrading::HslParams hsl;
    hsl.hueCenter = 120.0f;
    hsl.hueShift = 45.0f;
    grading->setHslParams(hsl);

    auto saved = grading->captureState();
    grading->setBasicEnabled(true);
    grading->setHslParams({});
    grading->restoreState(saved);
    EXPECT_FALSE(grading->basicEnabled());
    EXPECT_FLOAT_EQ(grading->hslParams().hueShift, 45.0f);
    EXPECT_FLOAT_EQ(grading->curveLUT(ColorGrading::CurveRed)[51], 0.35f);

    EffectStack stack;
    stack.addEffect(std::move(grading));
    const auto passes = stack.evaluate(0);
    ASSERT_EQ(passes.size(), 4u); // base, curves, HSL, sharpen
    EXPECT_EQ(passes[0].type, EffectType::ColorGrading);
    ASSERT_EQ(passes[0].params.size(), 28u);
    EXPECT_FLOAT_EQ(passes[0].params[0], 0.0f);   // Basic bypassed
    EXPECT_FLOAT_EQ(passes[0].params[8], 100.0f); // neutral saturation
    EXPECT_EQ(passes[1].params.size(), 24u);
    EXPECT_EQ(passes[2].params.size(), 9u);
    EXPECT_EQ(passes[3].type, EffectType::Sharpen);
    ASSERT_EQ(passes[3].params.size(), 3u);
    EXPECT_FLOAT_EQ(passes[3].params[0], 2.0f);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Factory tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(EffectFactoryTest, CreateAllTypes)
{
    for (int i = 0; i < static_cast<int>(EffectType::Count); ++i) {
        const auto type = static_cast<EffectType>(i);
        auto fx = createEffect(type);
        ASSERT_NE(fx, nullptr) << "Failed for type " << i;
        if (type == EffectType::LumetriColor) {
            // Legacy alias kept only for serialized-project numbering: it is
            // intentionally constructed as ColorGrading (see createEffect).
            EXPECT_EQ(fx->effectType(), EffectType::ColorGrading);
        } else {
            EXPECT_EQ(fx->effectType(), type);
        }
    }
}

TEST(EffectFactoryTest, InvalidType)
{
    auto fx = createEffect(EffectType::Count);
    EXPECT_EQ(fx, nullptr);
}

TEST(EffectFactoryTest, EffectTypeNames)
{
    EXPECT_STREQ(effectTypeName(EffectType::ColorCorrect), "Color Correct");
    EXPECT_STREQ(effectTypeName(EffectType::Blur), "Gaussian Blur");
    EXPECT_STREQ(effectTypeName(EffectType::Sharpen), "Sharpen");
    EXPECT_STREQ(effectTypeName(EffectType::Glow), "Glow");
    EXPECT_STREQ(effectTypeName(EffectType::ChromaKey), "Ultra Key");
    EXPECT_STREQ(effectTypeName(EffectType::Transform2D), "Transform 2D");
    EXPECT_STREQ(effectTypeName(EffectType::Tint), "Tint");
}

// ═══════════════════════════════════════════════════════════════════════════
//  EffectStack tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(EffectStackTest, DefaultEmpty)
{
    EffectStack stack;
    EXPECT_EQ(stack.effectCount(), 0u);
    EXPECT_TRUE(stack.isEmpty());
    EXPECT_FALSE(stack.hasActiveEffects());
}

TEST(EffectStackTest, AddEffect)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    EXPECT_EQ(stack.effectCount(), 1u);
    EXPECT_FALSE(stack.isEmpty());
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::ColorCorrect);
}

TEST(EffectStackTest, AddMultiple)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());
    stack.addEffect(std::make_unique<Sharpen>());
    EXPECT_EQ(stack.effectCount(), 3u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::ColorCorrect);
    EXPECT_EQ(stack.effect(1).effectType(), EffectType::Blur);
    EXPECT_EQ(stack.effect(2).effectType(), EffectType::Sharpen);
}

TEST(EffectStackTest, InsertEffect)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Sharpen>());
    stack.insertEffect(1, std::make_unique<Blur>());
    EXPECT_EQ(stack.effectCount(), 3u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::ColorCorrect);
    EXPECT_EQ(stack.effect(1).effectType(), EffectType::Blur);
    EXPECT_EQ(stack.effect(2).effectType(), EffectType::Sharpen);
}

TEST(EffectStackTest, InsertBeyondEnd)
{
    EffectStack stack;
    stack.insertEffect(99, std::make_unique<Blur>());
    EXPECT_EQ(stack.effectCount(), 1u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::Blur);
}

TEST(EffectStackTest, RemoveEffect)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());
    auto removed = stack.removeEffect(0);
    ASSERT_NE(removed, nullptr);
    EXPECT_EQ(removed->effectType(), EffectType::ColorCorrect);
    EXPECT_EQ(stack.effectCount(), 1u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::Blur);
}

TEST(EffectStackTest, RemoveInvalid)
{
    EffectStack stack;
    auto removed = stack.removeEffect(0);
    EXPECT_EQ(removed, nullptr);
}

TEST(EffectStackTest, MoveEffect)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());
    stack.addEffect(std::make_unique<Sharpen>());

    // Move Sharpen (index 2) to index 0
    stack.moveEffect(2, 0);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::Sharpen);
    EXPECT_EQ(stack.effect(1).effectType(), EffectType::ColorCorrect);
    EXPECT_EQ(stack.effect(2).effectType(), EffectType::Blur);
}

TEST(EffectStackTest, MoveEffectSameIndex)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());
    stack.moveEffect(0, 0); // no-op
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::ColorCorrect);
}

TEST(EffectStackTest, FindById)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());

    auto targetId = stack.effect(1).id();
    auto* found = stack.effectById(targetId);
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->effectType(), EffectType::Blur);
}

TEST(EffectStackTest, FindByIdNotFound)
{
    EffectStack stack;
    EXPECT_EQ(stack.effectById(999), nullptr);
}

TEST(EffectStackTest, IndexOf)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());

    auto id0 = stack.effect(0).id();
    auto id1 = stack.effect(1).id();

    EXPECT_EQ(stack.indexOf(id0), 0u);
    EXPECT_EQ(stack.indexOf(id1), 1u);
    EXPECT_EQ(stack.indexOf(999), 2u); // not found = effectCount
}

TEST(EffectStackTest, HasActiveEffects)
{
    EffectStack stack;
    EXPECT_FALSE(stack.hasActiveEffects());

    stack.addEffect(std::make_unique<ColorCorrect>());
    EXPECT_TRUE(stack.hasActiveEffects());

    stack.effect(0).setEnabled(false);
    EXPECT_FALSE(stack.hasActiveEffects());
}

TEST(EffectStackTest, Evaluate)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<Blur>());
    stack.addEffect(std::make_unique<Glow>());

    auto snapshots = stack.evaluate(0);
    ASSERT_EQ(snapshots.size(), 2u);
    EXPECT_EQ(snapshots[0].type, EffectType::Blur);
    EXPECT_EQ(snapshots[0].params.size(), Blur::ParamCount);
    EXPECT_EQ(snapshots[1].type, EffectType::Glow);
    EXPECT_EQ(snapshots[1].params.size(), 3u);
}

TEST(EffectStackTest, EvaluateSkipsDisabled)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<Blur>());
    stack.addEffect(std::make_unique<Glow>());
    stack.effect(0).setEnabled(false);

    auto snapshots = stack.evaluate(0);
    ASSERT_EQ(snapshots.size(), 1u);
    EXPECT_EQ(snapshots[0].type, EffectType::Glow);
}

TEST(EffectStackTest, CloneStack)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());
    stack.effect(1).setEnabled(false);

    auto cloned = stack.clone();
    ASSERT_NE(cloned, nullptr);
    EXPECT_EQ(cloned->effectCount(), 2u);
    EXPECT_EQ(cloned->effect(0).effectType(), EffectType::ColorCorrect);
    EXPECT_EQ(cloned->effect(1).effectType(), EffectType::Blur);
    EXPECT_FALSE(cloned->effect(1).isEnabled());
}

// ═══════════════════════════════════════════════════════════════════════════
//  EffectCommands tests
// ═══════════════════════════════════════════════════════════════════════════

TEST(EffectCommandTest, AddEffectCommand)
{
    EffectStack stack;
    CommandStack cmds;

    cmds.execute(std::make_unique<AddEffectCommand>(&stack, EffectType::Blur));
    EXPECT_EQ(stack.effectCount(), 1u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::Blur);

    cmds.undo();
    EXPECT_EQ(stack.effectCount(), 0u);

    cmds.redo();
    EXPECT_EQ(stack.effectCount(), 1u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::Blur);
}

TEST(EffectCommandTest, AddEffectDescription)
{
    EffectStack stack;
    auto cmd = std::make_unique<AddEffectCommand>(&stack, EffectType::ColorCorrect);
    EXPECT_EQ(cmd->description(), "Add Color Correct");
}

TEST(EffectCommandTest, RemoveEffectCommand)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());

    CommandStack cmds;
    cmds.execute(std::make_unique<RemoveEffectCommand>(&stack, 0));
    EXPECT_EQ(stack.effectCount(), 1u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::Blur);

    cmds.undo();
    EXPECT_EQ(stack.effectCount(), 2u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::ColorCorrect);
    EXPECT_EQ(stack.effect(1).effectType(), EffectType::Blur);
}

TEST(EffectCommandTest, MoveEffectCommand)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    stack.addEffect(std::make_unique<Blur>());
    stack.addEffect(std::make_unique<Sharpen>());

    CommandStack cmds;
    cmds.execute(std::make_unique<MoveEffectCommand>(&stack, 2, 0));
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::Sharpen);
    EXPECT_EQ(stack.effect(1).effectType(), EffectType::ColorCorrect);
    EXPECT_EQ(stack.effect(2).effectType(), EffectType::Blur);

    cmds.undo();
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::ColorCorrect);
    EXPECT_EQ(stack.effect(1).effectType(), EffectType::Blur);
    EXPECT_EQ(stack.effect(2).effectType(), EffectType::Sharpen);
}

TEST(EffectCommandTest, SetParamCommand)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<Blur>());
    auto id = stack.effect(0).id();

    CommandStack cmds;
    cmds.execute(std::make_unique<SetEffectParamCommand>(&stack, id, Blur::Radius, 20.0f));
    EXPECT_FLOAT_EQ(stack.effect(0).evalParam(Blur::Radius, 0), 20.0f);

    cmds.undo();
    EXPECT_FLOAT_EQ(stack.effect(0).evalParam(Blur::Radius, 0), 15.0f); // default
}

TEST(EffectCommandTest, SetParamMerge)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<Blur>());
    auto id = stack.effect(0).id();

    CommandStack cmds;
    cmds.execute(std::make_unique<SetEffectParamCommand>(&stack, id, Blur::Radius, 10.0f));
    cmds.execute(std::make_unique<SetEffectParamCommand>(&stack, id, Blur::Radius, 15.0f));
    cmds.execute(std::make_unique<SetEffectParamCommand>(&stack, id, Blur::Radius, 20.0f));

    EXPECT_FLOAT_EQ(stack.effect(0).evalParam(Blur::Radius, 0), 20.0f);

    // All merged into one undo step
    cmds.undo();
    EXPECT_FLOAT_EQ(stack.effect(0).evalParam(Blur::Radius, 0), 15.0f);
}

TEST(EffectCommandTest, SetParamNoMergeDifferentParam)
{
    EffectStack stack;
    // Blur is single-param now, so exercise no-merge with a multi-param effect:
    // setting two DIFFERENT params must produce two separate undo steps.
    stack.addEffect(std::make_unique<Sharpen>());
    auto id = stack.effect(0).id();

    CommandStack cmds;
    cmds.execute(std::make_unique<SetEffectParamCommand>(&stack, id, Sharpen::Amount, 2.0f));
    cmds.execute(std::make_unique<SetEffectParamCommand>(&stack, id, Sharpen::Radius, 3.0f));

    // Different params don't merge — one undo reverts only the most recent (Radius).
    cmds.undo();
    EXPECT_FLOAT_EQ(stack.effect(0).evalParam(Sharpen::Radius, 0), 1.0f); // back to default
    EXPECT_FLOAT_EQ(stack.effect(0).evalParam(Sharpen::Amount, 0), 2.0f); // still changed
}

TEST(EffectCommandTest, SetEffectEnabledCommand)
{
    EffectStack stack;
    stack.addEffect(std::make_unique<ColorCorrect>());
    auto id = stack.effect(0).id();

    CommandStack cmds;
    cmds.execute(std::make_unique<SetEffectEnabledCommand>(&stack, id, false));
    EXPECT_FALSE(stack.effect(0).isEnabled());

    cmds.undo();
    EXPECT_TRUE(stack.effect(0).isEnabled());

    cmds.redo();
    EXPECT_FALSE(stack.effect(0).isEnabled());
}

TEST(EffectCommandTest, AddRemoveRoundTrip)
{
    EffectStack stack;
    CommandStack cmds;

    cmds.execute(std::make_unique<AddEffectCommand>(&stack, EffectType::Glow));
    cmds.execute(std::make_unique<AddEffectCommand>(&stack, EffectType::ChromaKey));
    EXPECT_EQ(stack.effectCount(), 2u);

    cmds.execute(std::make_unique<RemoveEffectCommand>(&stack, 0));
    EXPECT_EQ(stack.effectCount(), 1u);
    EXPECT_EQ(stack.effect(0).effectType(), EffectType::ChromaKey);

    cmds.undo(); // undo remove
    EXPECT_EQ(stack.effectCount(), 2u);

    cmds.undo(); // undo add ChromaKey
    EXPECT_EQ(stack.effectCount(), 1u);

    cmds.undo(); // undo add Glow
    EXPECT_EQ(stack.effectCount(), 0u);
}

// ═══════════════════════════════════════════════════════════════════════════
//  Built-in effect parameter checks
// ═══════════════════════════════════════════════════════════════════════════

TEST(EffectParamsTest, BlurDefaults)
{
    Blur fx;
    EXPECT_FLOAT_EQ(fx.evalParam(Blur::Radius, 0), 15.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Blur::RepeatEdgePixels, 0), 1.0f);
    // Sigma is derived as radius/3.0 — not a user-facing param.
    EXPECT_FLOAT_EQ(fx.param(Blur::Radius).minVal, 0.0f);
    EXPECT_FLOAT_EQ(fx.param(Blur::Radius).maxVal, 100.0f);
    EXPECT_FLOAT_EQ(fx.param(Blur::RepeatEdgePixels).minVal, 0.0f);
    EXPECT_FLOAT_EQ(fx.param(Blur::RepeatEdgePixels).maxVal, 1.0f);
}

TEST(EffectParamsTest, SharpenDefaults)
{
    Sharpen fx;
    EXPECT_FLOAT_EQ(fx.evalParam(Sharpen::Amount, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Sharpen::Radius, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Sharpen::Threshold, 0), 0.0f);
}

TEST(EffectParamsTest, GlowDefaults)
{
    Glow fx;
    EXPECT_FLOAT_EQ(fx.evalParam(Glow::GlowThreshold, 0), 0.8f);
    EXPECT_FLOAT_EQ(fx.evalParam(Glow::Intensity, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Glow::GlowRadius, 0), 10.0f);
}

TEST(EffectParamsTest, ChromaKeyDefaults)
{
    ChromaKey fx;
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::KeyColorR, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::KeyColorG, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::KeyColorB, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::Transparency, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::Tolerance, 0), 50.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::Pedestal, 0), 10.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::Desaturate, 0), 25.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::Saturation, 0), 100.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::Hue, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::Luminance, 0), 100.0f);
}

TEST(EffectParamsTest, ChromaKeyPresetsKeepForegroundOpaque)
{
    ChromaKey fx;
    for (int preset = 0; preset < 3; ++preset) {
        fx.param(ChromaKey::Transparency).track.setDefaultValue(45.0f);
        fx.applyPreset(preset);
        EXPECT_FLOAT_EQ(fx.evalParam(ChromaKey::Transparency, 0), 0.0f);
    }
}

TEST(EffectParamsTest, Transform2DDefaults)
{
    Transform2D fx;
    EXPECT_FLOAT_EQ(fx.evalParam(Transform2D::OffsetX, 0), 0.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Transform2D::Scale, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(Transform2D::AnchorX, 0), 0.5f);
    EXPECT_FLOAT_EQ(fx.evalParam(Transform2D::AnchorY, 0), 0.5f);
}

TEST(EffectParamsTest, ColorCorrectGammaDefault)
{
    ColorCorrect fx;
    EXPECT_FLOAT_EQ(fx.evalParam(ColorCorrect::Gamma, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ColorCorrect::Gain, 0), 1.0f);
    EXPECT_FLOAT_EQ(fx.evalParam(ColorCorrect::Lift, 0), 0.0f);
}

// ── LUT cubes are immutable shared snapshots ───────────────────────────────
// The render thread used to read the live LUT effect (and re-upload its data
// every frame). Snapshots now carry the loaded cube; a reload publishes a new
// cube with a new id (the GPU texture cache key), clones share theirs.
namespace {
std::string writeCubeFile(const char* name, float scale)
{
    const auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream out(path);
    out << "TITLE \"test\"\nLUT_3D_SIZE 2\n";
    for (int b = 0; b < 2; ++b)
        for (int g = 0; g < 2; ++g)
            for (int r = 0; r < 2; ++r)
                out << r * scale << ' ' << g * scale << ' ' << b * scale << '\n';
    return path.string();
}
} // namespace

TEST(LUTTest, SnapshotCarriesTheLoadedCubeAndReloadsGetNewIds)
{
    const std::string identity = writeCubeFile("rt_test_identity.cube", 1.0f);
    const std::string half = writeCubeFile("rt_test_half.cube", 0.5f);

    EffectStack stack;
    auto lut = std::make_unique<LUT>();
    LUT* live = lut.get();
    EXPECT_FALSE(live->hasLUT());
    stack.addEffect(std::move(lut));

    // Nothing loaded: the snapshot says so instead of the GPU reusing a stale cube.
    auto snaps = stack.evaluate(0);
    ASSERT_EQ(snaps.size(), 1u);
    EXPECT_EQ(snaps[0].lut, nullptr);

    ASSERT_TRUE(live->loadCubeFile(identity));
    const auto first = live->cube();
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->size, 2);
    EXPECT_EQ(first->data.size(), 2u * 2u * 2u * 3u);
    snaps = stack.evaluate(0);
    EXPECT_EQ(snaps[0].lut, first);

    // A clone shares the immutable cube (same GPU texture).
    auto copy = live->clone();
    EXPECT_EQ(static_cast<LUT&>(*copy).cube(), first);

    // A reload publishes a new cube; holders of the old one keep it.
    ASSERT_TRUE(live->loadCubeFile(half));
    const auto second = live->cube();
    ASSERT_NE(second, nullptr);
    EXPECT_NE(second->id, first->id);
    EXPECT_FLOAT_EQ(second->data[3], 0.5f);   // voxel (1,0,0) red
    EXPECT_FLOAT_EQ(first->data[3], 1.0f);    // the old snapshot is untouched
    EXPECT_EQ(stack.evaluate(0)[0].lut, second);

    // A bad file leaves the loaded cube in place.
    EXPECT_FALSE(live->loadCubeFile("does-not-exist.cube"));
    EXPECT_EQ(live->cube(), second);

    std::filesystem::remove(identity);
    std::filesystem::remove(half);
}

// ─── Effect registry: every effect defined once ─────────────────────────────

TEST(EffectRegistry, EveryTypeHasOneDefinitionWithAUniqueKey)
{
    std::set<std::string> keys;
    size_t listed = 0;
    for (int t = 0; t < static_cast<int>(rt::EffectType::Count); ++t) {
        const auto type = static_cast<rt::EffectType>(t);
        const auto& def = rt::effectDef(type);
        EXPECT_EQ(def.type, type) << "type " << t << " has no definition";
        EXPECT_TRUE(keys.insert(def.key).second) << "duplicate key " << def.key;
        ++listed;
    }
    EXPECT_EQ(rt::allEffectDefs().size(), listed);
}

TEST(EffectRegistry, DefaultsLieInRangeAndGroupsAreWellFormed)
{
    for (const auto& def : rt::allEffectDefs()) {
        SCOPED_TRACE(def.key);
        EXPECT_EQ(def.has(rt::EffectFlag::Audio) || def.has(rt::EffectFlag::TimeOnly),
                  def.shader == nullptr);
        for (size_t i = 0; i < def.params.size(); ++i) {
            const auto& p = def.params[i];
            SCOPED_TRACE(p.name);
            EXPECT_LE(p.min, p.max);
            EXPECT_GE(p.def, p.min);
            EXPECT_LE(p.def, p.max);
            if (p.kind == rt::ParamKind::Choice)
                EXPECT_EQ(static_cast<size_t>(p.max) + 1, p.choices.size());
            if (p.kind == rt::ParamKind::ColorR) {
                ASSERT_LT(i + 2, def.params.size());
                EXPECT_EQ(def.params[i + 1].kind, rt::ParamKind::ColorG);
                EXPECT_EQ(def.params[i + 2].kind, rt::ParamKind::ColorB);
                EXPECT_NE(p.group, nullptr);
            }
        }
    }
}

// Every shader an effect names has a source in shaders/ (the build compiles
// each .comp to .spv), and clock-driven effects leave the time / beat slots
// free (an effect that used them for its own parameter would be overwritten).
TEST(EffectRegistry, ShadersExistAndClockSlotsAreFree)
{
    const auto shaderDir =
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "shaders";
    for (const auto& def : rt::allEffectDefs()) {
        SCOPED_TRACE(def.key);
        if (def.shader) {
            std::string src = def.shader;
            const std::string ext = ".spv";
            ASSERT_GT(src.size(), ext.size());
            ASSERT_EQ(src.substr(src.size() - ext.size()), ext);
            src.resize(src.size() - ext.size());
            EXPECT_TRUE(std::filesystem::exists(shaderDir / src)) << src;
        }
        // Push-constant capacity (Color Grading packs its table into several
        // GPU passes, so its table may be longer).
        if (def.type != rt::EffectType::ColorGrading && def.type != rt::EffectType::LumetriColor)
            EXPECT_LE(def.params.size(), size_t{28});
        // A slot is free when the table stops before it or reserves it
        // with a hidden placeholder.
        auto slotFree = [&](size_t slot) {
            return def.params.size() <= slot ||
                   def.params[slot].kind == rt::ParamKind::Hidden;
        };
        if (def.has(rt::EffectFlag::ProceduralTime))
            EXPECT_TRUE(slotFree(rt::kGlitchTimeSlot));
        if (def.has(rt::EffectFlag::BeatReact))
            EXPECT_LE(def.params.size(), rt::kBeatPulseSlot);
        if (def.has(rt::EffectFlag::ClipLength)) {
            EXPECT_TRUE(def.has(rt::EffectFlag::ProceduralTime));
            EXPECT_TRUE(slotFree(rt::kClipLengthSlot));
        }
    }
}

// Message Window gets the clock and the clip length, so it can close
// before the clip ends; params after the reserved slots pass through.
TEST(EffectRegistry, MessageWindowGetsClockAndClipLength)
{
    rt::EffectStack stack;
    auto fx = rt::createEffect(rt::EffectType::MessageWindow);
    fx->param(19).track.setDefaultValue(0.4f);   // Close Duration
    stack.addEffect(std::move(fx));
    const auto snaps = stack.evaluate(rt::secondsToTicks(1.5), rt::secondsToTicks(4.0));
    ASSERT_EQ(snaps.size(), 1u);
    ASSERT_GT(snaps[0].params.size(), size_t{20});
    EXPECT_NEAR(snaps[0].params[rt::kGlitchTimeSlot], 1.5f, 1e-4f);
    EXPECT_NEAR(snaps[0].params[rt::kClipLengthSlot], 4.0f, 1e-4f);
    EXPECT_FLOAT_EQ(snaps[0].params[19], 0.4f);
    EXPECT_FLOAT_EQ(snaps[0].params[1], 380.0f);   // the game's width

    // Animate (appended at 21) shows above its two timers, Open / Close
    // Duration; every param appears once in the display order.
    const auto& def = rt::effectDef(rt::EffectType::MessageWindow);
    ASSERT_EQ(def.params.size(), 22u);
    EXPECT_STREQ(def.params[21].name, "Animate");
    ASSERT_EQ(def.params[21].choices.size(), 4u);
    ASSERT_EQ(def.displayOrder.size(), def.params.size());
    std::vector<uint8_t> sorted = def.displayOrder;
    std::sort(sorted.begin(), sorted.end());
    for (size_t i = 0; i < sorted.size(); ++i) EXPECT_EQ(sorted[i], i);
    const auto pos = [&](uint8_t p) {
        return std::find(def.displayOrder.begin(), def.displayOrder.end(), p)
             - def.displayOrder.begin();
    };
    EXPECT_EQ(pos(21) + 1, pos(18));
    EXPECT_EQ(pos(18) + 1, pos(19));

    EXPECT_TRUE(rt::effectDef(rt::EffectType::MessageWindow).has(rt::EffectFlag::FullFrame));
    EXPECT_TRUE(rt::effectDef(rt::EffectType::OtsLeft).has(rt::EffectFlag::FullFrame));
    EXPECT_FALSE(rt::effectDef(rt::EffectType::Hologram).has(rt::EffectFlag::FullFrame));
}

// A created effect carries exactly the table's parameters, in order, and
// the table keeps the names and flags the rest of the code uses.
TEST(EffectRegistry, CreatedEffectsMatchTheirDefinition)
{
    for (int t = 0; t < static_cast<int>(rt::EffectType::Count); ++t) {
        const auto type = static_cast<rt::EffectType>(t);
        const auto& def = rt::effectDef(type);
        SCOPED_TRACE(def.key);
        EXPECT_STREQ(rt::effectTypeName(type), def.name);
        EXPECT_EQ(rt::isAudioEffect(type), def.has(rt::EffectFlag::Audio));
        EXPECT_EQ(rt::isProceduralTimeEffect(type),
                  def.has(rt::EffectFlag::ProceduralTime));
        EXPECT_EQ(rt::isBeatReactEffect(type), def.has(rt::EffectFlag::BeatReact));

        auto fx = rt::createEffect(type);
        ASSERT_NE(fx, nullptr);
        // Ots defaults come from the user's JSON presets; compare the rest.
        const bool otsPreset = type == rt::EffectType::OtsLeft ||
                               type == rt::EffectType::OtsRight ||
                               type == rt::EffectType::OtsIntro;
        ASSERT_EQ(fx->paramCount(), def.params.size());
        for (size_t i = 0; i < def.params.size(); ++i) {
            const auto& p = def.params[i];
            SCOPED_TRACE(p.name);
            EXPECT_EQ(fx->param(i).name, p.name);
            EXPECT_FLOAT_EQ(fx->param(i).minVal, p.min);
            EXPECT_FLOAT_EQ(fx->param(i).maxVal, p.max);
            if (!otsPreset)
                EXPECT_FLOAT_EQ(fx->param(i).track.evaluate(0), p.def);
            EXPECT_EQ(fx->param(i).track.keyframeCount(), 0u);
        }
    }
}
// clone() and undo/redo's assignStateFrom() carry state beyond parameters.
// (Beat onsets used to be dropped by assignStateFrom: an undo on a beat
// effect lost its detected beats.)
TEST(EffectRegistry, CloneAndAssignKeepSubclassState)
{
    auto beat = createEffect(EffectType::BeatZoom);
    auto* beatFx = dynamic_cast<BeatReactEffect*>(beat.get());
    ASSERT_NE(beatFx, nullptr);
    beatFx->setBeatTimes({0.5f, 1.25f});
    beatFx->setAudioSourceId(42);
    beat->param(BeatReactEffect::BPM).track.writeValue(0, 90.0f);

    auto copy = beat->clone();
    auto* beatCopy = dynamic_cast<BeatReactEffect*>(copy.get());
    ASSERT_NE(beatCopy, nullptr);
    EXPECT_EQ(beatCopy->beatTimes(), beatFx->beatTimes());
    EXPECT_EQ(beatCopy->audioSourceId(), 42u);
    EXPECT_FLOAT_EQ(copy->evalParam(BeatReactEffect::BPM, 0), 90.0f);
    EXPECT_NE(copy->id(), beat->id());

    auto restored = createEffect(EffectType::BeatZoom);
    restored->assignStateFrom(*beat);
    EXPECT_EQ(static_cast<BeatReactEffect&>(*restored).beatTimes(), beatFx->beatTimes());
    EXPECT_EQ(static_cast<BeatReactEffect&>(*restored).audioSourceId(), 42u);

    ColorGrading grading;
    grading.setHslEnabled(false);
    grading.setVignetteEnabled(false);
    auto gradingCopy = grading.clone();
    auto* gc = dynamic_cast<ColorGrading*>(gradingCopy.get());
    ASSERT_NE(gc, nullptr);
    EXPECT_FALSE(gc->hslEnabled());
    EXPECT_FALSE(gc->vignetteEnabled());

    // A plain table-built effect keeps its type and every parameter.
    Blur blur;
    blur.setEnabled(false);
    blur.param(Blur::Radius).track.addKeyframe(0, 3.0f);
    blur.param(Blur::Radius).track.addKeyframe(48000, 9.0f);
    auto blurCopy = blur.clone();
    EXPECT_EQ(blurCopy->effectType(), EffectType::Blur);
    EXPECT_FALSE(blurCopy->isEnabled());
    EXPECT_EQ(blurCopy->param(Blur::Radius).track.keyframeCount(), 2u);
    EXPECT_FLOAT_EQ(blurCopy->evalParam(Blur::Radius, 24000), 6.0f);
}

// Every effect, every parameter moved off its default, survives save/load.
TEST(EffectRegistry, EveryEffectRoundTripsThroughTheProjectFile)
{
    auto project = Project::createNew("Effects");
    auto* track = project->sequence(0)->addVideoTrack("FX");
    auto clip = std::make_unique<VideoClip>("C:/fx.mp4");
    clip->setDuration(48000);
    for (int t = 0; t < static_cast<int>(EffectType::Count); ++t) {
        auto fx = createEffect(static_cast<EffectType>(t));
        ASSERT_NE(fx, nullptr);
        for (size_t i = 0; i < fx->paramCount(); ++i) {
            auto& p = fx->param(i);
            p.track.writeValue(0, p.minVal + 0.3f * (p.maxVal - p.minVal));
        }
        clip->effects().addEffect(std::move(fx));
    }
    const Clip* original = track->addClip(std::move(clip));
    const uint64_t clipId = original->id();

    ProjectSerializer serializer;
    auto loaded = serializer.deserialize(serializer.serialize(*project));
    ASSERT_NE(loaded, nullptr);
    const Clip* reloaded = nullptr;
    for (size_t ti = 0; ti < loaded->sequence(0)->trackCount(); ++ti) {
        const Track* tr = loaded->sequence(0)->track(ti);
        const size_t idx = tr ? tr->findClipIndexById(clipId) : 0;
        if (tr && idx < tr->clipCount())
            reloaded = tr->clip(idx);
    }
    ASSERT_NE(reloaded, nullptr);
    ASSERT_EQ(reloaded->effects().effectCount(), original->effects().effectCount());
    for (size_t e = 0; e < original->effects().effectCount(); ++e) {
        const auto& a = original->effects().effect(e);
        const auto& b = reloaded->effects().effect(e);
        SCOPED_TRACE(effectDef(a.effectType()).key);
        ASSERT_EQ(a.paramCount(), b.paramCount());
        for (size_t i = 0; i < a.paramCount(); ++i)
            EXPECT_FLOAT_EQ(a.evalParam(i, 0), b.evalParam(i, 0)) << a.param(i).name;
    }
}

// ─── Echo planning (Premiere Time > Echo) ───────────────────────────────────

namespace {

rt::EffectStack echoStack(float echoTime, float count, float start, float decay, float op)
{
    rt::EffectStack stack;
    auto fx = rt::createEffect(rt::EffectType::Echo);
    fx->param(0).track.setDefaultValue(echoTime);
    fx->param(1).track.setDefaultValue(count);
    fx->param(2).track.setDefaultValue(start);
    fx->param(3).track.setDefaultValue(decay);
    fx->param(4).track.setDefaultValue(op);
    stack.addEffect(std::move(fx));
    return stack;
}

} // namespace

TEST(Echo, NoEchoEffectMeansNoPlan)
{
    rt::EffectStack stack;
    stack.addEffect(rt::createEffect(rt::EffectType::Mosaic));
    EXPECT_TRUE(rt::planEcho(stack, 0, 48000, 0).empty());
    // And Echo never reaches the GPU.
    auto echo = echoStack(-0.5f, 2, 1, 1, 0);
    EXPECT_TRUE(echo.evaluate(48000).empty());
}

TEST(Echo, AddStacksOldestFirstWithDecayingOpacity)
{
    // 3 echoes, 0.25 s apart, decay 0.5, Add; well inside a 10 s clip.
    auto stack = echoStack(-0.25f, 3, 1.0f, 0.5f, 0);
    const auto plan = rt::planEcho(stack, 5 * rt::kTicksPerSecond, 10 * rt::kTicksPerSecond, 0);
    ASSERT_EQ(plan.size(), 4u);
    // Bottom first: k = 3, 2, 1, then the current frame on top.
    EXPECT_EQ(plan[0].index, 3);
    EXPECT_EQ(plan[3].index, 0);
    EXPECT_EQ(plan[0].tickOffset, -3 * rt::kTicksPerSecond / 4);
    EXPECT_EQ(plan[3].tickOffset, 0);
    EXPECT_FLOAT_EQ(plan[0].opacity, 0.125f);
    EXPECT_FLOAT_EQ(plan[2].opacity, 0.5f);
    EXPECT_FLOAT_EQ(plan[3].opacity, 1.0f);
    EXPECT_EQ(plan[0].blendMode, 0);   // bottom keeps the clip's own mode
    for (size_t i = 1; i < plan.size(); ++i) EXPECT_EQ(plan[i].blendMode, 3);   // Add
}

TEST(Echo, CopiesOutsideTheClipAreDropped)
{
    auto stack = echoStack(-0.5f, 4, 1.0f, 1.0f, 0);
    // 0.75 s into the clip: only the echo at -0.5 s exists besides "now".
    const auto plan = rt::planEcho(stack, rt::kTicksPerSecond * 3 / 4, 10 * rt::kTicksPerSecond, 0);
    ASSERT_EQ(plan.size(), 2u);
    EXPECT_EQ(plan[0].index, 1);
    EXPECT_EQ(plan[1].index, 0);
}

TEST(Echo, OperatorsMapToBlendModesAndOrder)
{
    const int64_t t = 5 * rt::kTicksPerSecond, len = 10 * rt::kTicksPerSecond;
    auto modeOf = [&](float op) { return rt::planEcho(echoStack(-0.1f, 1, 1, 1, op), t, len, 0)[1].blendMode; };
    EXPECT_EQ(modeOf(1), 12);   // Maximum -> Lighten
    EXPECT_EQ(modeOf(2), 11);   // Minimum -> Darken
    EXPECT_EQ(modeOf(3), 2);    // Screen
    EXPECT_EQ(modeOf(4), 0);    // Composite In Back

    // In Front: current frame at the bottom, echo drawn over it.
    const auto front = rt::planEcho(echoStack(-0.1f, 1, 1, 1, 5), t, len, 0);
    ASSERT_EQ(front.size(), 2u);
    EXPECT_EQ(front[0].index, 0);
    EXPECT_EQ(front[1].index, 1);

    // Blend: running average, layer i at 1/(i+1).
    const auto blend = rt::planEcho(echoStack(-0.1f, 2, 1, 1, 6), t, len, 0);
    ASSERT_EQ(blend.size(), 3u);
    EXPECT_FLOAT_EQ(blend[0].opacity, 1.0f);
    EXPECT_FLOAT_EQ(blend[1].opacity, 0.5f);
    EXPECT_NEAR(blend[2].opacity, 1.0f / 3.0f, 1e-6f);
}

TEST(Echo, DisabledOrZeroEchoesLeavesJustTheClip)
{
    auto stack = echoStack(-0.1f, 0, 1, 1, 0);
    const auto plan = rt::planEcho(stack, 48000, 480000, 7);
    ASSERT_EQ(plan.size(), 1u);
    EXPECT_EQ(plan[0].blendMode, 7);   // the clip's own blend mode survives
    stack.effect(0).setEnabled(false);
    EXPECT_TRUE(rt::planEcho(stack, 48000, 480000, 0).empty());
}
