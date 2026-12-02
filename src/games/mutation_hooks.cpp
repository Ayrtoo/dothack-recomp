#include "dothack/imoq_hooks.h"

extern void dothack_force_link_ovl_demo();
extern void dothack_force_link_ovl_toppage();
extern void dothack_force_link_ovl_desktop();
extern void dothack_force_link_ovl_gcmn();

extern void sub_00102180_0x102180(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_00104D80_0x104d80(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_001051C0_0x1051c0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_0015A650_0x15a650(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace ovl_gcmn
{
    extern void sub_0042FC10_0x42fc10(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_0042FD60_0x42fd60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_00430160_0x430160(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_00430A80_0x430a80(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}

namespace
{
    struct InstallMutationHooks
    {
        InstallMutationHooks()
        {
            DothackHookConfig cfg{};
            cfg.gameName = "MUTATION";

            cfg.forceLinkDemo = &dothack_force_link_ovl_demo;
            cfg.forceLinkToppage = &dothack_force_link_ovl_toppage;
            cfg.forceLinkDesktop = &dothack_force_link_ovl_desktop;
            cfg.forceLinkGcmn = &dothack_force_link_ovl_gcmn;

            cfg.virtualWidthAddr = 0x24FCE8u;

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

            cfg.spriteMakePacketAddr = 0x15A650u;
            cfg.spriteMakePacketEnd = 0x15B850u;
            cfg.origSpriteMakePacket = &sub_0015A650_0x15a650;

            cfg.spriteLayerGpOffset = -0x7198;
            cfg.spriteFrameRaOffset = 0x80u;
            cfg.spriteDrawWrapperRa = 0x15A634u;
            cfg.spriteDrawWrapperGpRaOffFresh = 0x0u;
            cfg.spriteDrawWrapperGpRaOffResumed = 0x90u;
            cfg.menuDimmerGrandParentRa = 0x43333Cu;
            cfg.fieldSmokeOverlayGrandParentRa = 0x4CEB04u;

            cfg.damageSpriteDirectRa = 0x4304FCu;
            cfg.damageSpriteWrapperRa = 0x15C5E4u;
            cfg.damageSpriteWrapperParentRa = 0x4304DCu;
            cfg.damageSpriteWrapperRaOffFresh = 0x10u;
            cfg.damageSpriteWrapperRaOffResumed = 0xA0u;

            cfg.worldToScreenAddr = 0x42FD60u;
            cfg.worldToScreenEnd = 0x42FEA0u;
            cfg.origWorldToScreen = &ovl_gcmn::sub_0042FD60_0x42fd60;

            cfg.worldToScreenVisAddr = 0x42FC10u;
            cfg.worldToScreenVisEnd = 0x42FD60u;
            cfg.origWorldToScreenVis = &ovl_gcmn::sub_0042FC10_0x42fc10;

            cfg.hpBarWorldToScreenRa = 0x436138u;
            cfg.hpBarFillDrawRa = 0x43634Cu;
            cfg.hpBarBgDrawRa = 0x4363B0u;

            cfg.targetReticleVisRa = 0x434674u;
            cfg.targetReticleCornerRas[0] = 0x43478Cu;
            cfg.targetReticleCornerRas[1] = 0x4347C0u;
            cfg.targetReticleCornerRas[2] = 0x4347F4u;
            cfg.targetReticleCornerRas[3] = 0x434824u;
            cfg.targetTagDrawRa = 0x434944u;
            cfg.targetBigDiamondDrawRa = 0x434A08u;
            cfg.targetSmallDiamondDrawRa = 0x434BA8u;

            cfg.enemyTagTextDirectRa = 0x4366F4u;
            cfg.enemyTagBoxDrawRa = 0x4367A8u;

            cfg.damageNumbersAddr = 0x430160u;
            cfg.origDamageNumbers = &ovl_gcmn::sub_00430160_0x430160;

            cfg.speechBubbleDrawAddr = 0x430A80u;
            cfg.origSpeechBubbleDraw = &ovl_gcmn::sub_00430A80_0x430a80;
            cfg.speechBubbleXOffset = 0x2C4u;

            dothackInstallHooks(cfg);
        }
    };

    static const InstallMutationHooks g_installMutationHooks;
}
