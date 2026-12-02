#include "dothack/imoq_hooks.h"

extern void dothack_force_link_ovl_demo();
extern void dothack_force_link_ovl_toppage();
extern void dothack_force_link_ovl_desktop();
extern void dothack_force_link_ovl_gcmn();

extern void sub_00102180_0x102180(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_00104D80_0x104d80(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_001051C0_0x1051c0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_0015A610_0x15a610(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace ovl_gcmn
{
    extern void sub_0042D690_0x42d690(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_0042D7E0_0x42d7e0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_0042DBE0_0x42dbe0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_0042E500_0x42e500(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}

namespace
{
    struct InstallInfectionHooks
    {
        InstallInfectionHooks()
        {
            DothackHookConfig cfg{};
            cfg.gameName = "INFECTION";

            cfg.forceLinkDemo = &dothack_force_link_ovl_demo;
            cfg.forceLinkToppage = &dothack_force_link_ovl_toppage;
            cfg.forceLinkDesktop = &dothack_force_link_ovl_desktop;
            cfg.forceLinkGcmn = &dothack_force_link_ovl_gcmn;

            cfg.virtualWidthAddr = 0x246A68u;

            cfg.perspProjAddr = 0x102180u;
            cfg.origPerspProj = &sub_00102180_0x102180;

            cfg.analogStickAddr = 0x1025D0u;

            cfg.sifFreeSysMemoryAddr = 0x0011EE00u;
            cfg.sifFreeIopHeapAddr = 0x0011EE78u;

            cfg.adddf3Addr = 0x00128AB0u;
            cfg.subdf3Addr = 0x00128B08u;
            cfg.fixunsdfdiAddr = 0x001282B0u;
            cfg.fixunssfdiAddr = 0x001283C8u;

            cfg.viewSetViewportAddr = 0x104D80u;
            cfg.viewSetViewportEnd = 0x1051C0u;
            cfg.origViewSetViewport = &sub_00104D80_0x104d80;

            cfg.viewSetOffsetAddr = 0x1053F0u;
            cfg.viewSetOffsetEnd = 0x105620u;
            cfg.origViewSetOffset = &sub_001051C0_0x1051c0;

            cfg.spriteMakePacketAddr = 0x15A610u;
            cfg.spriteMakePacketEnd = 0x15B810u;
            cfg.origSpriteMakePacket = &sub_0015A610_0x15a610;

            cfg.spriteLayerGpOffset = -0x7198;
            cfg.spriteFrameRaOffset = 0x80u;
            cfg.spriteDrawWrapperRa = 0x15A5F4u;
            cfg.spriteDrawWrapperGpRaOffFresh = 0x0u;
            cfg.spriteDrawWrapperGpRaOffResumed = 0x90u;
            cfg.menuDimmerGrandParentRa = 0x430DB4u;
            cfg.fieldSmokeOverlayGrandParentRa = 0x4CC544u;

            cfg.damageSpriteDirectRa = 0x42DF7Cu;
            cfg.damageSpriteWrapperRa = 0x15C5A4u;
            cfg.damageSpriteWrapperParentRa = 0x42DF5Cu;
            cfg.damageSpriteWrapperRaOffFresh = 0x10u;
            cfg.damageSpriteWrapperRaOffResumed = 0xA0u;

            cfg.worldToScreenAddr = 0x42D7E0u;
            cfg.worldToScreenEnd = 0x42D920u;
            cfg.origWorldToScreen = &ovl_gcmn::sub_0042D7E0_0x42d7e0;

            cfg.worldToScreenVisAddr = 0x42D690u;
            cfg.worldToScreenVisEnd = 0x42D7E0u;
            cfg.origWorldToScreenVis = &ovl_gcmn::sub_0042D690_0x42d690;

            cfg.hpBarWorldToScreenRa = 0x433BB8u;
            cfg.hpBarFillDrawRa = 0x433DCCu;
            cfg.hpBarBgDrawRa = 0x433E30u;

            cfg.targetReticleVisRa = 0x4320ECu;
            cfg.targetReticleCornerRas[0] = 0x432204u;
            cfg.targetReticleCornerRas[1] = 0x432238u;
            cfg.targetReticleCornerRas[2] = 0x43226Cu;
            cfg.targetReticleCornerRas[3] = 0x43229Cu;
            cfg.targetTagDrawRa = 0x4323BCu;
            cfg.targetBigDiamondDrawRa = 0x432480u;
            cfg.targetSmallDiamondDrawRa = 0x432620u;

            cfg.enemyTagTextDirectRa = 0x434174u;
            cfg.enemyTagBoxDrawRa = 0x434228u;

            cfg.damageNumbersAddr = 0x42DBE0u;
            cfg.origDamageNumbers = &ovl_gcmn::sub_0042DBE0_0x42dbe0;

            cfg.speechBubbleDrawAddr = 0x42E500u;
            cfg.origSpeechBubbleDraw = &ovl_gcmn::sub_0042E500_0x42e500;
            cfg.speechBubbleXOffset = 0x2C4u;

            dothackInstallHooks(cfg);
        }
    };

    static const InstallInfectionHooks g_installInfectionHooks;
}
