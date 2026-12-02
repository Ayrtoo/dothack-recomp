#include "dothack/imoq_hooks.h"

extern void dothack_force_link_ovl_demo();
extern void dothack_force_link_ovl_toppage();
extern void dothack_force_link_ovl_desktop();
extern void dothack_force_link_ovl_gcmn();

extern void sub_001021D0_0x1021d0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_00104DD0_0x104dd0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_001051F0_0x1051f0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_0015A600_0x15a600(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace ovl_gcmn
{
    extern void sub_00518C40_0x518c40(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_00518D90_0x518d90(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_00519190_0x519190(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_00519AB0_0x519ab0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}

namespace
{
    struct InstallOutbreakHooks
    {
        InstallOutbreakHooks()
        {
            DothackHookConfig cfg{};
            cfg.gameName = "OUTBREAK";

            cfg.forceLinkDemo = &dothack_force_link_ovl_demo;
            cfg.forceLinkToppage = &dothack_force_link_ovl_toppage;
            cfg.forceLinkDesktop = &dothack_force_link_ovl_desktop;
            cfg.forceLinkGcmn = &dothack_force_link_ovl_gcmn;

            cfg.virtualWidthAddr = 0x2AECE8u;

            cfg.perspProjAddr = 0x1021D0u;
            cfg.origPerspProj = &sub_001021D0_0x1021d0;

            cfg.analogStickAddr = 0x102620u;

            cfg.sifFreeSysMemoryAddr = 0x0011EE40u;
            cfg.sifFreeIopHeapAddr = 0x0011EEB8u;

            cfg.adddf3Addr = 0x00128AF0u;
            cfg.subdf3Addr = 0x00128B48u;
            cfg.fixunsdfdiAddr = 0x001282F0u;
            cfg.fixunssfdiAddr = 0x00128408u;

            cfg.viewSetViewportAddr = 0x104DD0u;
            cfg.viewSetViewportEnd = 0x1051F0u;
            cfg.origViewSetViewport = &sub_00104DD0_0x104dd0;

            cfg.viewSetOffsetAddr = 0x105420u;
            cfg.viewSetOffsetEnd = 0x105650u;
            cfg.origViewSetOffset = &sub_001051F0_0x1051f0;

            cfg.spriteMakePacketAddr = 0x15A600u;
            cfg.spriteMakePacketEnd = 0x15B7F0u;
            cfg.origSpriteMakePacket = &sub_0015A600_0x15a600;

            cfg.spriteLayerGpOffset = -0x7198;
            cfg.spriteFrameRaOffset = 0x80u;
            cfg.spriteDrawWrapperRa = 0x15A5E4u;
            cfg.spriteDrawWrapperGpRaOffFresh = 0x0u;
            cfg.spriteDrawWrapperGpRaOffResumed = 0x90u;
            cfg.menuDimmerGrandParentRa = 0x51C36Cu;
            cfg.fieldSmokeOverlayGrandParentRa = 0x5B8624u;

            cfg.damageSpriteDirectRa = 0x51952Cu;
            cfg.damageSpriteWrapperRa = 0x15C594u;
            cfg.damageSpriteWrapperParentRa = 0x51950Cu;
            cfg.damageSpriteWrapperRaOffFresh = 0x10u;
            cfg.damageSpriteWrapperRaOffResumed = 0xA0u;

            cfg.worldToScreenAddr = 0x518D90u;
            cfg.worldToScreenEnd = 0x518ED0u;
            cfg.origWorldToScreen = &ovl_gcmn::sub_00518D90_0x518d90;

            cfg.worldToScreenVisAddr = 0x518C40u;
            cfg.worldToScreenVisEnd = 0x518D90u;
            cfg.origWorldToScreenVis = &ovl_gcmn::sub_00518C40_0x518c40;

            cfg.hpBarWorldToScreenRa = 0x51F168u;
            cfg.hpBarFillDrawRa = 0x51F380u;
            cfg.hpBarBgDrawRa = 0x51F3E4u;

            cfg.targetReticleVisRa = 0x51D6A4u;
            cfg.targetReticleCornerRas[0] = 0x51D7BCu;
            cfg.targetReticleCornerRas[1] = 0x51D7F0u;
            cfg.targetReticleCornerRas[2] = 0x51D824u;
            cfg.targetReticleCornerRas[3] = 0x51D854u;
            cfg.targetTagDrawRa = 0x51D974u;
            cfg.targetBigDiamondDrawRa = 0x51DA38u;
            cfg.targetSmallDiamondDrawRa = 0x51DBD8u;

            cfg.enemyTagTextDirectRa = 0x51F72Cu;
            cfg.enemyTagBoxDrawRa = 0x51F7E0u;

            cfg.damageNumbersAddr = 0x519190u;
            cfg.origDamageNumbers = &ovl_gcmn::sub_00519190_0x519190;

            cfg.speechBubbleDrawAddr = 0x519AB0u;
            cfg.origSpeechBubbleDraw = &ovl_gcmn::sub_00519AB0_0x519ab0;
            cfg.speechBubbleXOffset = 0x2C4u;

            dothackInstallHooks(cfg);
        }
    };

    static const InstallOutbreakHooks g_installOutbreakHooks;
}
