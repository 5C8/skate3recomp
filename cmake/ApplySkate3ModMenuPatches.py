"""S3Native mod menu code patches (tools/s3native_port/lane_b_code): gate the 360 instructions that
correspond to the PS3 JIT patches on g_skate3_mod_menu_patch[] flags. Run after codegen
(cmake/CodegenTargets.cmake); idempotent; every site must match exactly once or the build stops."""
import os, sys

SITES = [
    ('Walk/Skate Out Of Bounds', '0x82DB80F8', 'skate3_recomp.94.cpp',
     '\tctx.r10.s64 = 1;\n\t// stb r10,65(r11)\n\tREX_STORE_U8(ctx.r11.u32 + 65, ctx.r10.u8);',
     '\tctx.r10.s64 = 1;\n\t// stb r10,65(r11)\n\tif (!g_skate3_mod_menu_patch[kS3nWalkSkateOob]) REX_STORE_U8(ctx.r11.u32 + 65, ctx.r10.u8);'),
    ('Walk/Skate Out Of Bounds', '0x82DB8118', 'skate3_recomp.94.cpp',
     '\tctx.r10.s64 = 1;\n\t// stb r10,69(r11)\n\tREX_STORE_U8(ctx.r11.u32 + 69, ctx.r10.u8);',
     '\tctx.r10.s64 = 1;\n\t// stb r10,69(r11)\n\tif (!g_skate3_mod_menu_patch[kS3nWalkSkateOob]) REX_STORE_U8(ctx.r11.u32 + 69, ctx.r10.u8);'),
    ('Walk/Skate Out Of Bounds', '0x82DB81A8', 'skate3_recomp.94.cpp',
     '\tif (!ctx.cr6.eq) goto loc_82DB81AC;\n\t// stb r10,65(r11)\n\tREX_STORE_U8(ctx.r11.u32 + 65, ctx.r10.u8);',
     '\tif (!ctx.cr6.eq) goto loc_82DB81AC;\n\t// stb r10,65(r11)\n\tif (!g_skate3_mod_menu_patch[kS3nWalkSkateOob]) REX_STORE_U8(ctx.r11.u32 + 65, ctx.r10.u8);'),
    ('Walk/Skate Out Of Bounds', '0x82DB81F4', 'skate3_recomp.94.cpp',
     '\tif (!ctx.cr6.eq) goto loc_82DB81F8;\n\t// stb r10,69(r11)\n\tREX_STORE_U8(ctx.r11.u32 + 69, ctx.r10.u8);',
     '\tif (!ctx.cr6.eq) goto loc_82DB81F8;\n\t// stb r10,69(r11)\n\tif (!g_skate3_mod_menu_patch[kS3nWalkSkateOob]) REX_STORE_U8(ctx.r11.u32 + 69, ctx.r10.u8);'),
    ('Walk/Skate Out Of Bounds', '0x82DB82F4', 'skate3_recomp.94.cpp',
     '\tif (!ctx.cr6.eq) goto loc_82DB82F8;\n\t// stb r10,65(r11)\n\tREX_STORE_U8(ctx.r11.u32 + 65, ctx.r10.u8);',
     '\tif (!ctx.cr6.eq) goto loc_82DB82F8;\n\t// stb r10,65(r11)\n\tif (!g_skate3_mod_menu_patch[kS3nWalkSkateOob]) REX_STORE_U8(ctx.r11.u32 + 65, ctx.r10.u8);'),
    ('Walk/Skate Out Of Bounds', '0x82DB8414', 'skate3_recomp.94.cpp',
     '\tif (!ctx.cr6.eq) goto loc_82DB8418;\n\t// stb r10,65(r11)\n\tREX_STORE_U8(ctx.r11.u32 + 65, ctx.r10.u8);',
     '\tif (!ctx.cr6.eq) goto loc_82DB8418;\n\t// stb r10,65(r11)\n\tif (!g_skate3_mod_menu_patch[kS3nWalkSkateOob]) REX_STORE_U8(ctx.r11.u32 + 65, ctx.r10.u8);'),
    ('No Black Screen Border (also forced on by the map loader)', '0x827FF74C', 'skate3_recomp.39.cpp',
     '\tctx.r11.s64 = 0;\n\t// stb r11,0(r31)\n\tREX_STORE_U8(ctx.r31.u32 + 0, ctx.r11.u8);',
     '\tctx.r11.s64 = 0;\n\t// stb r11,0(r31)\n\tif (!g_skate3_mod_menu_patch[kS3nBlackScreenBorder]) REX_STORE_U8(ctx.r31.u32 + 0, ctx.r11.u8);'),
    ('No Black Screen Border (also forced on by the map loader)', '0x827FF778', 'skate3_recomp.39.cpp',
     '\tctx.r9.u64 = __builtin_rotateleft64(ctx.r10.u32 | (ctx.r10.u64 << 32), 27) & 0x1;\n\t// stb r9,0(r31)\n\tREX_STORE_U8(ctx.r31.u32 + 0, ctx.r9.u8);',
     '\tctx.r9.u64 = __builtin_rotateleft64(ctx.r10.u32 | (ctx.r10.u64 << 32), 27) & 0x1;\n\t// stb r9,0(r31)\n\tif (!g_skate3_mod_menu_patch[kS3nBlackScreenBorder]) REX_STORE_U8(ctx.r31.u32 + 0, ctx.r9.u8);'),
    ('Easy Quad Tricks', '0x82D36994', 'skate3_recomp.88.cpp',
     '\t// fsubs f0,f0,f13\n\tctx.f0.f64 = double(float(ctx.f0.f64 - ctx.f13.f64));',
     '\t// fsubs f0,f0,f13\n\tctx.f0.f64 = g_skate3_mod_menu_patch[kS3nEasyQuadTricks] ? 3.402823466e+38 : double(float(ctx.f0.f64 - ctx.f13.f64));'),
    ('Tallys No Fall (1/2: wipeout grace timer)', '0x82D903E8', 'skate3_recomp.92.cpp',
     '\tctx.r8.u64 = REX_LOAD_U8(ctx.r3.u32 + 869);\n\t// lfs f0,192(r31)\n\tctx.fpscr.disableFlushModeUnconditional();\n\ttemp.u32 = REX_LOAD_U32(ctx.r31.u32 + 192);\n\tctx.f0.f64 = double(temp.f32);',
     '\tctx.r8.u64 = REX_LOAD_U8(ctx.r3.u32 + 869);\n\t// lfs f0,192(r31)\n\tctx.fpscr.disableFlushModeUnconditional();\n\ttemp.u32 = REX_LOAD_U32(ctx.r31.u32 + 192);\n\tctx.f0.f64 = g_skate3_mod_menu_patch[kS3nTallysNoFall] ? 1.0 : double(temp.f32);'),
    ('Tallys No Fall (1/2: wipeout grace timer)', '0x82D8FA1C', 'skate3_recomp.92.cpp',
     'loc_82D8FA1C:\n\t// lfs f0,192(r31)\n\tctx.fpscr.disableFlushModeUnconditional();\n\ttemp.u32 = REX_LOAD_U32(ctx.r31.u32 + 192);\n\tctx.f0.f64 = double(temp.f32);',
     'loc_82D8FA1C:\n\t// lfs f0,192(r31)\n\tctx.fpscr.disableFlushModeUnconditional();\n\ttemp.u32 = REX_LOAD_U32(ctx.r31.u32 + 192);\n\tctx.f0.f64 = g_skate3_mod_menu_patch[kS3nTallysNoFall] ? 1.0 : double(temp.f32);'),
    ('Tallys No Fall (3: byte 0xD93)', '0x82C03414', 'skate3_recomp.77.cpp',
     '\t// stb r5,3475(r6)\n\tREX_STORE_U8(ctx.r6.u32 + 3475, ctx.r5.u8);',
     '\t// stb r5,3475(r6)\n\tif (!g_skate3_mod_menu_patch[kS3nTallysNoFall]) REX_STORE_U8(ctx.r6.u32 + 3475, ctx.r5.u8);'),
    ('Tallys No Fall (4) == No Speed Caps', '0x82BE22F8', 'skate3_recomp.76.cpp',
     '\t// stb r10,69(r11)\n\tREX_STORE_U8(ctx.r11.u32 + 69, ctx.r10.u8);',
     '\t// stb r10,69(r11)\n\tif (!(g_skate3_mod_menu_patch[kS3nNoSpeedCaps] || g_skate3_mod_menu_patch[kS3nTallysNoFall])) REX_STORE_U8(ctx.r11.u32 + 69, ctx.r10.u8);'),
    ('No Air Timer', '0x82D8AFC4', 'skate3_recomp.92.cpp',
     '\t// stw r10,44(r31)\n\tREX_STORE_U32(ctx.r31.u32 + 44, ctx.r10.u32);',
     '\t// stw r10,44(r31)\n\tif (!g_skate3_mod_menu_patch[kS3nNoAirTimer]) REX_STORE_U32(ctx.r31.u32 + 44, ctx.r10.u32);'),
    ('Enable Kush Pops', '0x82D346AC', 'skate3_recomp.88.cpp',
     '\t// stb r9,173(r3)\n\tREX_STORE_U8(ctx.r3.u32 + 173, ctx.r9.u8);',
     '\t// stb r9,173(r3)\n\tREX_STORE_U8(ctx.r3.u32 + 173, g_skate3_mod_menu_patch[kS3nKushPops] ? uint8_t(1) : ctx.r9.u8);'),
    ('Enable Kush Pops', '0x82D34488', 'skate3_recomp.88.cpp',
     '\t// stb r30,173(r31)\n\tREX_STORE_U8(ctx.r31.u32 + 173, ctx.r30.u8);',
     '\t// stb r30,173(r31)\n\tif (!g_skate3_mod_menu_patch[kS3nKushPops]) REX_STORE_U8(ctx.r31.u32 + 173, ctx.r30.u8);'),
    ('Disable Park Blur', '0x827F4E5C', 'skate3_recomp.39.cpp',
     '\t// li r11,286\n\tctx.r11.s64 = 286;',
     '\t// li r11,286\n\tctx.r11.s64 = g_skate3_mod_menu_patch[kS3nNoParkBlur] ? 21 : 286;'),
    ('Disable Replay Blur', '0x827F4EE0', 'skate3_recomp.39.cpp',
     '\t// li r11,4414\n\tctx.r11.s64 = 4414;',
     '\t// li r11,4414\n\tctx.r11.s64 = g_skate3_mod_menu_patch[kS3nNoReplayBlur] ? 21 : 4414;'),
    ('Better Party Play (HasCustomSkater)', '0x82559550', 'skate3_recomp.16.cpp',
     '\t// stw r10,32(r5)\n\tREX_STORE_U32(ctx.r5.u32 + 32, ctx.r10.u32);',
     '\t// stw r10,32(r5)\n\tREX_STORE_U32(ctx.r5.u32 + 32, g_skate3_mod_menu_patch[kS3nBetterPartyPlay] ? 1u : ctx.r10.u32);'),
    ('Better Party Play (HasCustomSkater)', '0x8260EDF0', 'skate3_recomp.22.cpp',
     '\t// stw r23,32(r7)\n\tREX_STORE_U32(ctx.r7.u32 + 32, ctx.r23.u32);',
     '\t// stw r23,32(r7)\n\tREX_STORE_U32(ctx.r7.u32 + 32, g_skate3_mod_menu_patch[kS3nBetterPartyPlay] ? 1u : ctx.r23.u32);'),
    ('Walk in Air (S3Native has no AoB for it, so the feature is dead there)', '0x82D32F0C', 'skate3_recomp.88.cpp',
     '\t// stb r6,328(r11)\n\tREX_STORE_U8(ctx.r11.u32 + 328, ctx.r6.u8);',
     '\t// stb r6,328(r11)\n\tif (!g_skate3_mod_menu_patch[kS3nWalkInAir]) REX_STORE_U8(ctx.r11.u32 + 328, ctx.r6.u8);'),
    ('No HoM Slowdown (XBox2ExecutionMan::SetTimerHz, lane_e_leftovers)', '0x82966928', 'skate3_recomp.53.cpp',
     '\tctx.r9.s64 = ctx.r10.s32;\n\t// std r9,24(r3)\n\tREX_STORE_U64(ctx.r3.u32 + 24, ctx.r9.u64);',
     '\tctx.r9.s64 = ctx.r10.s32;\n\t// std r9,24(r3)\n\tif (!g_skate3_mod_menu_patch[kS3nNoHomSlowdown]) REX_STORE_U64(ctx.r3.u32 + 24, ctx.r9.u64);'),
    ('Jump Height', 'lane_a', 'skate3_recomp.91.cpp',
     '\t// lfs f0,1488(r29)\n\tctx.fpscr.disableFlushModeUnconditional();\n\ttemp.u32 = REX_LOAD_U32(ctx.r29.u32 + 1488);\n\tctx.f0.f64 = double(temp.f32);',
     '\t// lfs f0,1488(r29)\n\tctx.fpscr.disableFlushModeUnconditional();\n\ttemp.u32 = REX_LOAD_U32(ctx.r29.u32 + 1488);\n\tctx.f0.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vJumpHeight]; if (s3nv == s3nv) ctx.f0.f64 = s3nv; }'),
    ('Hippy Height', 'lane_a', 'skate3_recomp.91.cpp',
     '\t// lfs f0,1488(r9)\n\tctx.fpscr.disableFlushMode();\n\ttemp.u32 = REX_LOAD_U32(ctx.r9.u32 + 1488);\n\tctx.f0.f64 = double(temp.f32);',
     '\t// lfs f0,1488(r9)\n\tctx.fpscr.disableFlushMode();\n\ttemp.u32 = REX_LOAD_U32(ctx.r9.u32 + 1488);\n\tctx.f0.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vHippyHeight]; if (s3nv == s3nv) ctx.f0.f64 = s3nv; }'),
    ('Ollie Height 1', 'lane_a', 'skate3_recomp.92.cpp',
     '\tctx.f4.f64 = double(float(ctx.f5.f64 - ctx.f27.f64));\n\t// lfs f13,16760(r6)\n\ttemp.u32 = REX_LOAD_U32(ctx.r6.u32 + 16760);\n\tctx.f13.f64 = double(temp.f32);',
     '\tctx.f4.f64 = double(float(ctx.f5.f64 - ctx.f27.f64));\n\t// lfs f13,16760(r6)\n\ttemp.u32 = REX_LOAD_U32(ctx.r6.u32 + 16760);\n\tctx.f13.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vOllieHeight]; if (s3nv == s3nv) ctx.f13.f64 = s3nv; }'),
    ('Ollie Height 2', 'lane_a', 'skate3_recomp.92.cpp',
     '\tctx.r10.s64 = -2113536000;\n\t// lfs f13,16760(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + 16760);\n\tctx.f13.f64 = double(temp.f32);',
     '\tctx.r10.s64 = -2113536000;\n\t// lfs f13,16760(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + 16760);\n\tctx.f13.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vOllieHeight]; if (s3nv == s3nv) ctx.f13.f64 = s3nv; }'),
    ('Plant Speed', 'lane_a', 'skate3_recomp.89.cpp',
     '\t// lfs f13,-26216(r8)\n\tctx.fpscr.disableFlushMode();\n\ttemp.u32 = REX_LOAD_U32(ctx.r8.u32 + -26216);\n\tctx.f13.f64 = double(temp.f32);',
     '\t// lfs f13,-26216(r8)\n\tctx.fpscr.disableFlushMode();\n\ttemp.u32 = REX_LOAD_U32(ctx.r8.u32 + -26216);\n\tctx.f13.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vPlantSpeed]; if (s3nv == s3nv) ctx.f13.f64 = s3nv; }'),
    ('No Peds & Traffic', 'lane_a', 'skate3_recomp.28.cpp',
     'loc_826B7098:\n\t// lis r11,-32206\n\tctx.r11.s64 = -2110652416;\n\t// lfs f0,-22460(r11)\n\tctx.fpscr.disableFlushModeUnconditional();\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -22460);\n\tctx.f0.f64 = double(temp.f32);',
     'loc_826B7098:\n\t// lis r11,-32206\n\tctx.r11.s64 = -2110652416;\n\t// lfs f0,-22460(r11)\n\tctx.fpscr.disableFlushModeUnconditional();\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -22460);\n\tctx.f0.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vPedDensity]; if (s3nv == s3nv) ctx.f0.f64 = s3nv; }'),
    ('Transparency', 'lane_a', 'skate3_recomp.35.cpp',
     '\tctx.lr = 0x827899C4;\n\tREX_CALL_INDIRECT_FUNC(ctx.ctr.u32);\n\t// fmuls f0,f1,f31\n\tctx.fpscr.disableFlushModeUnconditional();\n\tctx.f0.f64 = double(float(ctx.f1.f64 * ctx.f31.f64));',
     '\tctx.lr = 0x827899C4;\n\tREX_CALL_INDIRECT_FUNC(ctx.ctr.u32);\n\t// fmuls f0,f1,f31\n\tctx.fpscr.disableFlushModeUnconditional();\n\tctx.f0.f64 = double(float(ctx.f1.f64 * ctx.f31.f64));\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vSkaterAlpha]; if (s3nv == s3nv) ctx.f0.f64 = double(float(ctx.f1.f64 * s3nv)); }'),
    ('Replay zoom max 1', 'lane_a', 'skate3_recomp.82.cpp',
     '\t// fmr f13,f0\n\tctx.f13.f64 = ctx.f0.f64;\n\t// lfs f12,-7388(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -7388);\n\tctx.f12.f64 = double(temp.f32);',
     '\t// fmr f13,f0\n\tctx.f13.f64 = ctx.f0.f64;\n\t// lfs f12,-7388(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -7388);\n\tctx.f12.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vReplayZoomMax]; if (s3nv == s3nv) ctx.f12.f64 = s3nv; }'),
    ('Replay zoom max 2', 'lane_a', 'skate3_recomp.82.cpp',
     '\t// fmr f1,f31\n\tctx.f1.f64 = ctx.f31.f64;\n\t// lfs f0,-7388(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -7388);\n\tctx.f0.f64 = double(temp.f32);',
     '\t// fmr f1,f31\n\tctx.f1.f64 = ctx.f31.f64;\n\t// lfs f0,-7388(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -7388);\n\tctx.f0.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vReplayZoomMax]; if (s3nv == s3nv) ctx.f0.f64 = s3nv; }'),
    ('Replay zoom min', 'lane_a', 'skate3_recomp.82.cpp',
     '\tctx.f0.f64 = double(float(ctx.f0.f64 + ctx.f31.f64));\n\t// lis r11,-32247\n\tctx.r11.s64 = -2113339392;\n\t// lfs f13,-5136(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -5136);\n\tctx.f13.f64 = double(temp.f32);',
     '\tctx.f0.f64 = double(float(ctx.f0.f64 + ctx.f31.f64));\n\t// lis r11,-32247\n\tctx.r11.s64 = -2113339392;\n\t// lfs f13,-5136(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -5136);\n\tctx.f13.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vReplayZoomMin]; if (s3nv == s3nv) ctx.f13.f64 = s3nv; }'),
    ('Instant Marker Teleport 1', 'lane_a', 'skate3_recomp.45.cpp',
     '\t// lfs f31,-28032(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -28032);\n\tctx.f31.f64 = double(temp.f32);\n\t// fcmpu cr6,f0,f13',
     '\t// lfs f31,-28032(r11)\n\ttemp.u32 = REX_LOAD_U32(ctx.r11.u32 + -28032);\n\tctx.f31.f64 = double(temp.f32);\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vMarkerDelay]; if (s3nv == s3nv) ctx.f31.f64 = s3nv; }\n\t// fcmpu cr6,f0,f13'),
    ('Instant Marker Teleport 2', 'lane_a', 'skate3_recomp.45.cpp',
     '\t// fmadds f31,f0,f13,f12\n\tctx.f31.f64 = double(float(std::fma(ctx.f0.f64, ctx.f13.f64, ctx.f12.f64)));\nloc_8289932C:',
     '\t// fmadds f31,f0,f13,f12\n\tctx.f31.f64 = double(float(std::fma(ctx.f0.f64, ctx.f13.f64, ctx.f12.f64)));\n\t{ const double s3nv = g_skate3_mod_menu_value[kS3vMarkerDelay]; if (s3nv == s3nv) ctx.f31.f64 = s3nv; }\nloc_8289932C:'),
]

def main(root):
    by_file = {}
    for site in SITES:
        by_file.setdefault(site[2], []).append(site)
    for name, sites in by_file.items():
        path = os.path.join(root, 'generated', name)
        text = open(path, encoding='utf-8', newline='').read()
        changed = False
        eol = '\r\n' if '\r\n' in text else '\n'
        for feature, ea, _, match, new in sites:
            match, new = match.replace('\n', eol), new.replace('\n', eol)
            if text.count(new) == 1:
                continue  # already applied
            n = text.count(match)
            if n != 1:
                sys.exit('mod-menu patch %s @%s: %d matches in %s' % (feature, ea, n, name))
            text = text.replace(match, new)
            changed = True
        if changed:
            if '#include "skate3_mod_menu_map.h"' not in text:
                text = text.replace('#include "skate3_init.h"' + eol,
                                    '#include "skate3_init.h"' + eol + '#include "skate3_mod_menu_map.h"' + eol, 1)
            open(path, 'w', encoding='utf-8', newline='').write(text)
            print('Applied S3Native mod menu patches in', path)

if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
