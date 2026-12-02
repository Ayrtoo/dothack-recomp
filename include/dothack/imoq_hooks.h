#pragma once

#include <cstdint>

#include "ps2_runtime.h"

struct DothackHookConfig
{
    const char *gameName = "INFECTION";

    void (*forceLinkDemo)() = nullptr;
    void (*forceLinkToppage)() = nullptr;
    void (*forceLinkDesktop)() = nullptr;
    void (*forceLinkGcmn)() = nullptr;

    uint32_t virtualWidthAddr = 0u;

    uint32_t perspProjAddr = 0u;
    PS2Runtime::RecompiledFunction origPerspProj = nullptr;

    uint32_t analogStickAddr = 0u;

    uint32_t sifFreeSysMemoryAddr = 0u;
    uint32_t sifFreeIopHeapAddr = 0u;

    // Native IEEE-754 overrides for 64-bit libgcc soft-float helpers that rely on
    // 64-bit BLEZ/BGTZ/BLTZ/BGEZ sign checks (fixes Status/Equipment missing labels
    // and __fixunsdfdi/__fixunssfdi 64-bit truncations).
    uint32_t adddf3Addr = 0u;
    uint32_t subdf3Addr = 0u;
    uint32_t fixunsdfdiAddr = 0u;
    uint32_t fixunssfdiAddr = 0u;

    uint32_t viewSetViewportAddr = 0u;
    uint32_t viewSetViewportEnd = 0u;
    PS2Runtime::RecompiledFunction origViewSetViewport = nullptr;

    uint32_t viewSetOffsetAddr = 0u;
    uint32_t viewSetOffsetEnd = 0u;
    PS2Runtime::RecompiledFunction origViewSetOffset = nullptr;

    uint32_t spriteMakePacketAddr = 0u;
    uint32_t spriteMakePacketEnd = 0u;
    PS2Runtime::RecompiledFunction origSpriteMakePacket = nullptr;

    int32_t spriteLayerGpOffset = -0x7198;
    uint32_t spriteFrameRaOffset = 0x80u;
    uint32_t spriteDrawWrapperRa = 0u;
    uint32_t spriteDrawWrapperGpRaOffFresh = 0x0u;
    uint32_t spriteDrawWrapperGpRaOffResumed = 0x90u;
    uint32_t menuDimmerGrandParentRa = 0u;
    uint32_t fieldSmokeOverlayGrandParentRa = 0u;

    uint32_t damageSpriteDirectRa = 0u;
    uint32_t damageSpriteWrapperRa = 0u;
    uint32_t damageSpriteWrapperParentRa = 0u;
    uint32_t damageSpriteWrapperRaOffFresh = 0x10u;
    uint32_t damageSpriteWrapperRaOffResumed = 0xA0u;

    uint32_t worldToScreenAddr = 0u;
    uint32_t worldToScreenEnd = 0u;
    PS2Runtime::RecompiledFunction origWorldToScreen = nullptr;

    uint32_t worldToScreenVisAddr = 0u;
    uint32_t worldToScreenVisEnd = 0u;
    PS2Runtime::RecompiledFunction origWorldToScreenVis = nullptr;
    uint32_t worldToScreenVisOutPtrRegFresh = 5u;
    uint32_t worldToScreenVisOutPtrRegResumed = 20u;

    uint32_t hpBarWorldToScreenRa = 0u;
    uint32_t hpBarFillDrawRa = 0u;
    uint32_t hpBarBgDrawRa = 0u;

    uint32_t targetReticleVisRa = 0u;
    uint32_t targetReticleCornerRas[4] = {0u, 0u, 0u, 0u};
    uint32_t targetTagDrawRa = 0u;
    uint32_t targetBigDiamondDrawRa = 0u;
    uint32_t targetSmallDiamondDrawRa = 0u;

    uint32_t enemyTagTextDirectRa = 0u;
    uint32_t enemyTagBoxDrawRa = 0u;

    uint32_t damageNumbersAddr = 0u;
    PS2Runtime::RecompiledFunction origDamageNumbers = nullptr;

    uint32_t speechBubbleDrawAddr = 0u;
    PS2Runtime::RecompiledFunction origSpeechBubbleDraw = nullptr;
    uint32_t speechBubbleXOffset = 0x2C4u;

    // CyberConnect2 ccView / ccSprite / ccLayer struct field offsets (default: INFECTION PAL)
    uint32_t viewOffsetScaleX = 0x230u;
    uint32_t viewOffsetCenterX = 0x238u;
    uint32_t viewOffsetX = 0x240u;
    uint32_t viewOffsetW = 0x248u;
    uint32_t viewOffsetLayerM00 = 0x190u;
    uint32_t viewOffsetLayerM30 = 0x1C0u;

    uint32_t spriteOffsetFlags = 0x04u;
    uint32_t spriteOffsetOffX = 0x34u;
    uint32_t spriteOffsetPosX = 0x40u;
    uint32_t spriteOffsetSizeX = 0x48u;
    uint32_t spriteOffsetCellW = 0x50u;
    uint32_t spriteOffsetCellH = 0x54u;
    uint32_t spriteOffsetLayer = 0xA8u;
    uint32_t spriteOffsetTex0 = 0xB0u;

    uint32_t layerOffsetView = 0x2Cu;

    uint32_t worldToScreenOutPtrRegFresh = 5u;
    uint32_t worldToScreenOutPtrRegResumed = 16u;
    uint32_t spriteRegResumed = 21u;
    uint32_t layerRegResumed = 19u;
};

void dothackInstallHooks(const DothackHookConfig &cfg);
