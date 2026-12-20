/*
 * Intel GMA integrated graphics (Gen4 / i965 class): register map
 *
 * Offsets and bit names follow the Linux i915 driver's i915_reg.h.
 *
 * Copyright (c) 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_INTEL_IGD_REGS_H
#define HW_DISPLAY_INTEL_IGD_REGS_H

/* PCI config space */
#define IGD_CFG_MGGC            0x52    /* mirror of the host bridge GGC */
#define IGD_CFG_BSM             0x5c    /* base of stolen memory */
#define IGD_CFG_MSAC            0x62    /* aperture size */
#define IGD_CFG_MSI             0x90
#define IGD_CFG_GDRST           0xc0    /* graphics reset */
#define   GDRST_RESET             (1 << 0)
#define IGD_CFG_GCFGC           0xf0
#define IGD_CFG_ASLS            0xfc    /* ACPI OpRegion */

/* host bridge config space */
#define HB_CFG_MCHBAR           0x48
#define HB_CFG_GGC              0x52
#define   GGC_VGA_DISABLE         (1 << 1)
#define   GGC_GMCH_ENABLED        (1 << 2)
#define   GGC_GMS_SHIFT           4
#define   GGC_GMS_MASK            (7 << 4)
#define HB_CFG_IFPADDR          0x70

/* BAR4 */
#define IGD_PIO_INDEX           0
#define IGD_PIO_DATA            4

/* GTT and command streamer */
#define PGETBL_CTL              0x02020
#define   PGETBL_ENABLED          (1 << 0)
#define   PGETBL_SIZE_512KB       (0 << 1)
#define PGTBL_ER                0x02024
#define PRB0_TAIL               0x02030
#define PRB0_HEAD               0x02034
#define PRB0_START              0x02038
#define PRB0_CTL                0x0203c
#define   TAIL_ADDR               0x001ffff8
#define   HEAD_WRAP_COUNT         0xffe00000
#define   HEAD_WRAP_ONE           0x00200000
#define   HEAD_ADDR               0x001ffffc
#define   RING_NR_PAGES           0x001ff000
#define   RING_VALID              (1 << 0)
#define PRB1_TAIL               0x02040
#define IPEIR_I965              0x02064
#define IPEHR_I965              0x02068
#define INSTDONE_I965           0x0206c
#define INSTPS                  0x02070
#define ACTHD_I965              0x02074
#define INSTDONE1               0x0207c
#define HWS_PGA                 0x02080
#define IPEIR                   0x02088
#define IPEHR                   0x0208c
#define INSTDONE                0x02090
#define HWSTAM                  0x02098
#define IER                     0x020a0
#define IIR                     0x020a4
#define IMR                     0x020a8
#define ISR                     0x020ac
#define   I915_DISPLAY_PORT_INTERRUPT             (1 << 17)
#define   I915_RENDER_COMMAND_PARSER_ERROR        (1 << 15)
#define   I915_DISPLAY_PLANE_A_FLIP_PENDING       (1 << 11)
#define   I915_DISPLAY_PLANE_B_FLIP_PENDING       (1 << 10)
#define   I915_DISPLAY_PIPE_A_VBLANK              (1 << 7)
#define   I915_DISPLAY_PIPE_A_EVENT               (1 << 6)
#define   I915_DISPLAY_PIPE_B_VBLANK              (1 << 5)
#define   I915_DISPLAY_PIPE_B_EVENT               (1 << 4)
#define   I915_USER_INTERRUPT                     (1 << 1)
#define EIR                     0x020b0
#define EMR                     0x020b4
#define ESR                     0x020b8
#define INSTPM                  0x020c0
#define ACTHD                   0x020c8
#define FENCE_REG_965_0         0x03000
#define   I965_FENCE_PITCH_SHIFT  2
#define   I965_FENCE_TILING_Y     (1 << 1)
#define   I965_FENCE_VALID        (1 << 0)
#define FBC_CONTROL             0x03208
#define FBC_STATUS              0x03210

/* GPIO / DDC */
#define GPIOA                   0x05010
#define GPIOC                   0x05018
#define GPIOH                   0x0502c
#define   GPIO_CLOCK_DIR_MASK     (1 << 0)
#define   GPIO_CLOCK_DIR_OUT      (1 << 1)
#define   GPIO_CLOCK_VAL_MASK     (1 << 2)
#define   GPIO_CLOCK_VAL_OUT      (1 << 3)
#define   GPIO_CLOCK_VAL_IN       (1 << 4)
#define   GPIO_CLOCK_PULLUP_DIS   (1 << 5)
#define   GPIO_DATA_DIR_MASK      (1 << 8)
#define   GPIO_DATA_DIR_OUT       (1 << 9)
#define   GPIO_DATA_VAL_MASK      (1 << 10)
#define   GPIO_DATA_VAL_OUT       (1 << 11)
#define   GPIO_DATA_VAL_IN        (1 << 12)
#define   GPIO_DATA_PULLUP_DIS    (1 << 13)
#define GMBUS0                  0x05100
#define GMBUS2                  0x05108

/* clocks */
#define DPLL_A                  0x06014
#define DPLL_B                  0x06018
#define   DPLL_VCO_ENABLE         (1u << 31)

#define PALETTE_A               0x0a000
#define PALETTE_B               0x0a800

#define DCC                     0x10200 /* MCHBAR mirror */

/* overlay */
#define OVADD                   0x30000
#define DOVSTA                  0x30008

/* pipe timings, per pipe 0x1000 apart */
#define HTOTAL_A                0x60000
#define VTOTAL_A                0x6000c
#define PIPEASRC                0x6001c
#define PIPE_TIMING(p, r)       ((r) + (p) * 0x1000)

/* ports */
#define ADPA                    0x61100
#define PORT_HOTPLUG_EN         0x61110
#define   CRT_HOTPLUG_FORCE_DETECT (1 << 3)
#define PORT_HOTPLUG_STAT       0x61114
#define   CRT_HOTPLUG_MONITOR_MASK (3 << 8)
#define   HOTPLUG_STAT_W1C        0x0000ffff
#define SDVOB                   0x61140
#define SDVOC                   0x61160
#define   SDVO_DETECTED           (1 << 2)
#define LVDS                    0x61180
#define   LVDS_PORT_EN            (1u << 31)
#define   LVDS_PIPEB_SELECT       (1 << 30)
#define PP_STATUS               0x61200
#define   PP_ON                   (1u << 31)
#define   PP_READY                (1 << 30)
#define PP_CONTROL              0x61204
#define   POWER_TARGET_ON         (1 << 0)
#define PFIT_CONTROL            0x61230

/* TV encoder */
#define TV_CTL                  0x68000
#define   TV_ENC_ENABLE           (1u << 31)
#define   TV_ENC_PIPEB_SELECT     (1 << 30)
#define   TV_FUSE_STATE_MASK      (3 << 4)
#define   TV_FUSE_STATE_DISABLED  (2 << 4)
#define   TV_TEST_MODE_MASK       (7 << 0)
#define   TV_TEST_MODE_MONITOR_DETECT (7 << 0)
#define TV_DAC                  0x68004
#define   TVDAC_STATE_CHG         (1u << 31)
#define   TVDAC_SENSE_MASK        (7 << 28)
#define   TVDAC_A_SENSE           (1 << 30)
#define   TVDAC_B_SENSE           (1 << 29)
#define   TVDAC_C_SENSE           (1 << 28)
#define   TVDAC_STATE_CHG_EN      (1 << 27)

/* pipes, per pipe 0x1000 apart */
#define PIPEA_DSL               0x70000
#define PIPEACONF               0x70008
#define   PIPECONF_ENABLE         (1u << 31)
#define   PIPECONF_ACTIVE         (1 << 30)
#define PIPEASTAT               0x70024
#define   PIPE_FIFO_UNDERRUN      (1u << 31)
#define   PIPE_START_VBLANK_STATUS (1 << 2)
#define   PIPE_VBLANK_STATUS      (1 << 1)
#define PIPEAFRAMEHIGH          0x70040
#define PIPEAFRAMEPIXEL         0x70044
#define PIPE_REG(p, r)          ((r) + (p) * 0x1000)

/* cursors, 0x40 apart */
#define CURACNTR                0x70080
#define CURABASE                0x70084
#define CURAPOS                 0x70088
#define CUR_REG(c, r)           ((r) + (c) * 0x40)
#define   CURSOR_MODE             0x27
#define   CURSOR_MODE_DISABLE     0x00
#define   CURSOR_MODE_64_ARGB_AX  0x27
#define   CURSOR_PIPE_SELECT_SHIFT 28
#define   CURSOR_POS_SIGN         0x8000
#define   CURSOR_POS_MASK         0x07ff

/* primary planes, per plane 0x1000 apart */
#define DSPACNTR                0x70180
#define   DISPLAY_PLANE_ENABLE    (1u << 31)
#define   DISPPLANE_PIXFORMAT_MASK (0xf << 26)
#define   DISPPLANE_8BPP          (0x2 << 26)
#define   DISPPLANE_15_16BPP      (0x4 << 26)
#define   DISPPLANE_16BPP         (0x5 << 26)
#define   DISPPLANE_32BPP_NO_ALPHA (0x6 << 26)
#define   DISPPLANE_32BPP         (0x7 << 26)
#define   DISPPLANE_SEL_PIPE_B    (1 << 24)
#define   DISPPLANE_TILED         (1 << 10)
#define DSPALINOFF              0x70184
#define DSPASTRIDE              0x70188
#define DSPASURF                0x7019c
#define DSPATILEOFF             0x701a4
#define PLANE_REG(q, r)         ((r) + (q) * 0x1000)

#define VGACNTRL                0x71400
#define   VGA_DISP_DISABLE        (1u << 31)

/* command streamer instructions */
#define CMD_CLIENT(dw)          ((dw) >> 29)
#define CLIENT_MI               0
#define CLIENT_2D               2
#define CLIENT_3D               3

#define MI_OPCODE(dw)           (((dw) >> 23) & 0x3f)
#define MI_NOOP                 0x00
#define MI_USER_INTERRUPT       0x02
#define MI_WAIT_FOR_EVENT       0x03
#define MI_FLUSH                0x04
#define MI_REPORT_HEAD          0x07
#define MI_BATCH_BUFFER_END     0x0a
#define MI_OVERLAY_FLIP         0x11
#define MI_LOAD_SCAN_LINES_INCL 0x12
#define MI_LOAD_SCAN_LINES_EXCL 0x13
#define MI_DISPLAY_FLIP         0x14
#define MI_SET_CONTEXT          0x18
#define MI_STORE_DWORD_IMM      0x20
#define   MI_MEM_VIRTUAL          (1 << 22)
#define MI_STORE_DWORD_INDEX    0x21
#define MI_LOAD_REGISTER_IMM    0x22
#define MI_STORE_REGISTER_MEM   0x24
#define MI_BATCH_BUFFER_START   0x31

#define BLT_OPCODE(dw)          (((dw) >> 22) & 0x7f)
#define XY_SETUP_BLT            0x01
#define XY_COLOR_BLT            0x50
#define XY_SRC_COPY_BLT         0x53
#define COLOR_BLT               0x40
#define SRC_COPY_BLT            0x43
#define   XY_BLT_WRITE_ALPHA      (1 << 21)
#define   XY_BLT_WRITE_RGB        (1 << 20)
#define   XY_BLT_SRC_TILED        (1 << 15)
#define   XY_BLT_DST_TILED        (1 << 11)
#define   BR13_DEPTH_SHIFT        24
#define   BR13_ROP_SHIFT          16

#endif
