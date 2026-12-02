#include "dothack/imoq_hooks.h"

extern void dothack_force_link_ovl_demo();
extern void dothack_force_link_ovl_toppage();
extern void dothack_force_link_ovl_desktop();
extern void dothack_force_link_ovl_gcmn();

extern void sub_001021D0_0x1021d0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_00104E40_0x104e40(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
extern void sub_0015A510_0x15a510(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace ovl_gcmn
{
    extern void sub_0051DF40_0x51df40(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_0051E090_0x51e090(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_0051E490_0x51e490(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    extern void sub_0051EDB0_0x51edb0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
}

namespace
{
    struct InstallQuarantineHooks
    {
        InstallQuarantineHooks()
        {
            DothackHookConfig cfg{};
            cfg.gameName = "QUARANTINE";

            cfg.forceLinkDemo = &dothack_force_link_ovl_demo;
            cfg.forceLinkToppage = &dothack_force_link_ovl_toppage;
            cfg.forceLinkDesktop = &dothack_force_link_ovl_desktop;
            cfg.forceLinkGcmn = &dothack_force_link_ovl_gcmn;

            cfg.virtualWidthAddr = 0x2B67E8u;

            cfg.perspProjAddr = 0x1021D0u;
            cfg.origPerspProj = &sub_001021D0_0x1021d0;

            cfg.analogStickAddr = 0x102620u;

            cfg.sifFreeSysMemoryAddr = 0x0011EC80u;
            cfg.sifFreeIopHeapAddr = 0x0011ECF8u;

            cfg.adddf3Addr = 0x00128930u;
            cfg.subdf3Addr = 0x00128988u;
            cfg.fixunsdfdiAddr = 0x00128130u;
            cfg.fixunssfdiAddr = 0x00128248u;

            cfg.viewSetViewportAddr = 0x104E40u;
            cfg.viewSetViewportEnd = 0x105260u;
            cfg.origViewSetViewport = &sub_00104E40_0x104e40;

            // ccView::SetOffset was dead-stripped by CodeWarrior in HACK.04E
            // (0x105260..0x105490 is ccView::SetScale, immediately followed by ccView::SetCamera @ 0x105490).
            cfg.viewSetOffsetAddr = 0u;
            cfg.viewSetOffsetEnd = 0u;
            cfg.origViewSetOffset = nullptr;

            cfg.spriteMakePacketAddr = 0x15A510u;
            cfg.spriteMakePacketEnd = 0x15B700u;
            cfg.origSpriteMakePacket = &sub_0015A510_0x15a510;

            cfg.spriteLayerGpOffset = -0x7198;
            cfg.spriteFrameRaOffset = 0x80u;
            cfg.spriteDrawWrapperRa = 0x15A4F4u;
            cfg.spriteDrawWrapperGpRaOffFresh = 0x0u;
            cfg.spriteDrawWrapperGpRaOffResumed = 0x90u;
            cfg.menuDimmerGrandParentRa = 0x52166Cu;
            cfg.fieldSmokeOverlayGrandParentRa = 0x5BDA04u;

            cfg.damageSpriteDirectRa = 0x51E82Cu;
            cfg.damageSpriteWrapperRa = 0x15C4A4u;
            cfg.damageSpriteWrapperParentRa = 0x51E80Cu;
            cfg.damageSpriteWrapperRaOffFresh = 0x10u;
            cfg.damageSpriteWrapperRaOffResumed = 0xA0u;

            cfg.worldToScreenAddr = 0x51E090u;
            cfg.worldToScreenEnd = 0x51E1D0u;
            cfg.origWorldToScreen = &ovl_gcmn::sub_0051E090_0x51e090;

            cfg.worldToScreenVisAddr = 0x51DF40u;
            cfg.worldToScreenVisEnd = 0x51E090u;
            cfg.origWorldToScreenVis = &ovl_gcmn::sub_0051DF40_0x51df40;

            cfg.hpBarWorldToScreenRa = 0x524468u;
            cfg.hpBarFillDrawRa = 0x524680u;
            cfg.hpBarBgDrawRa = 0x5246E4u;

            cfg.targetReticleVisRa = 0x5229A4u;
            cfg.targetReticleCornerRas[0] = 0x522ABCu;
            cfg.targetReticleCornerRas[1] = 0x522AF0u;
            cfg.targetReticleCornerRas[2] = 0x522B24u;
            cfg.targetReticleCornerRas[3] = 0x522B54u;
            cfg.targetTagDrawRa = 0x522C74u;
            cfg.targetBigDiamondDrawRa = 0x522D38u;
            cfg.targetSmallDiamondDrawRa = 0x522ED8u;

            cfg.enemyTagTextDirectRa = 0x524A2Cu;
            cfg.enemyTagBoxDrawRa = 0x524AE0u;

            cfg.damageNumbersAddr = 0x51E490u;
            cfg.origDamageNumbers = &ovl_gcmn::sub_0051E490_0x51e490;

            cfg.speechBubbleDrawAddr = 0x51EDB0u;
            cfg.origSpeechBubbleDraw = &ovl_gcmn::sub_0051EDB0_0x51edb0;
            cfg.speechBubbleXOffset = 0x2C4u;

            dothackInstallHooks(cfg);
        }
    };

    static const InstallQuarantineHooks g_installQuarantineHooks;
}
