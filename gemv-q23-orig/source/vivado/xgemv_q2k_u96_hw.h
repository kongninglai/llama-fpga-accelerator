// ==============================================================
// Vitis HLS - High-Level Synthesis from C, C++ and OpenCL v2022.2 (64-bit)
// Tool Version Limit: 2019.12
// Copyright 1986-2022 Xilinx, Inc. All Rights Reserved.
// ==============================================================
// CTRL
// 0x00 : Control signals
//        bit 0  - ap_start (Read/Write/COH)
//        bit 1  - ap_done (Read/COR)
//        bit 2  - ap_idle (Read)
//        bit 3  - ap_ready (Read/COR)
//        bit 7  - auto_restart (Read/Write)
//        bit 9  - interrupt (Read)
//        others - reserved
// 0x04 : Global Interrupt Enable Register
//        bit 0  - Global Interrupt Enable (Read/Write)
//        others - reserved
// 0x08 : IP Interrupt Enable Register (Read/Write)
//        bit 0 - enable ap_done interrupt (Read/Write)
//        bit 1 - enable ap_ready interrupt (Read/Write)
//        others - reserved
// 0x0c : IP Interrupt Status Register (Read/TOW)
//        bit 0 - ap_done (Read/TOW)
//        bit 1 - ap_ready (Read/TOW)
//        others - reserved
// 0x10 : Data signal of page_table
//        bit 31~0 - page_table[31:0] (Read/Write)
// 0x14 : Data signal of page_table
//        bit 31~0 - page_table[63:32] (Read/Write)
// 0x18 : reserved
// 0x20 : Data signal of activation
//        bit 31~0 - activation[31:0] (Read/Write)
// 0x24 : Data signal of activation
//        bit 31~0 - activation[63:32] (Read/Write)
// 0x28 : reserved
// 0x30 : Data signal of output_r
//        bit 31~0 - output_r[31:0] (Read/Write)
// 0x34 : Data signal of output_r
//        bit 31~0 - output_r[63:32] (Read/Write)
// 0x38 : reserved
// 0x40 : Data signal of weight_offset
//        bit 31~0 - weight_offset[31:0] (Read/Write)
// 0x44 : reserved
// 0x50 : Data signal of start_block
//        bit 31~0 - start_block[31:0] (Read/Write)
// 0x54 : reserved
// 0x60 : Data signal of nb
//        bit 31~0 - nb[31:0] (Read/Write)
// 0x64 : reserved
// 0x70 : Data signal of rows
//        bit 31~0 - rows[31:0] (Read/Write)
// 0x74 : reserved
// 0x80 : Data signal of status
//        bit 31~0 - status[31:0] (Read)
// 0x84 : Control signal of status
//        bit 0  - status_ap_vld (Read/COR)
//        others - reserved
// 0x90 : Data signal of weight_memory
//        bit 31~0 - weight_memory[31:0] (Read/Write)
// 0x94 : Data signal of weight_memory
//        bit 31~0 - weight_memory[63:32] (Read/Write)
// 0x98 : reserved
// 0xa0 : Data signal of weight_memory_odd
//        bit 31~0 - weight_memory_odd[31:0] (Read/Write)
// 0xa4 : Data signal of weight_memory_odd
//        bit 31~0 - weight_memory_odd[63:32] (Read/Write)
// 0xa8 : reserved
// (SC = Self Clear, COR = Clear on Read, TOW = Toggle on Write, COH = Clear on Handshake)

#define XGEMV_Q2K_U96_CTRL_ADDR_AP_CTRL                0x00
#define XGEMV_Q2K_U96_CTRL_ADDR_GIE                    0x04
#define XGEMV_Q2K_U96_CTRL_ADDR_IER                    0x08
#define XGEMV_Q2K_U96_CTRL_ADDR_ISR                    0x0c
#define XGEMV_Q2K_U96_CTRL_ADDR_PAGE_TABLE_DATA        0x10
#define XGEMV_Q2K_U96_CTRL_BITS_PAGE_TABLE_DATA        64
#define XGEMV_Q2K_U96_CTRL_ADDR_ACTIVATION_DATA        0x20
#define XGEMV_Q2K_U96_CTRL_BITS_ACTIVATION_DATA        64
#define XGEMV_Q2K_U96_CTRL_ADDR_OUTPUT_R_DATA          0x30
#define XGEMV_Q2K_U96_CTRL_BITS_OUTPUT_R_DATA          64
#define XGEMV_Q2K_U96_CTRL_ADDR_WEIGHT_OFFSET_DATA     0x40
#define XGEMV_Q2K_U96_CTRL_BITS_WEIGHT_OFFSET_DATA     32
#define XGEMV_Q2K_U96_CTRL_ADDR_START_BLOCK_DATA       0x50
#define XGEMV_Q2K_U96_CTRL_BITS_START_BLOCK_DATA       32
#define XGEMV_Q2K_U96_CTRL_ADDR_NB_DATA                0x60
#define XGEMV_Q2K_U96_CTRL_BITS_NB_DATA                32
#define XGEMV_Q2K_U96_CTRL_ADDR_ROWS_DATA              0x70
#define XGEMV_Q2K_U96_CTRL_BITS_ROWS_DATA              32
#define XGEMV_Q2K_U96_CTRL_ADDR_STATUS_DATA            0x80
#define XGEMV_Q2K_U96_CTRL_BITS_STATUS_DATA            32
#define XGEMV_Q2K_U96_CTRL_ADDR_STATUS_CTRL            0x84
#define XGEMV_Q2K_U96_CTRL_ADDR_WEIGHT_MEMORY_DATA     0x90
#define XGEMV_Q2K_U96_CTRL_BITS_WEIGHT_MEMORY_DATA     64
#define XGEMV_Q2K_U96_CTRL_ADDR_WEIGHT_MEMORY_ODD_DATA 0xa0
#define XGEMV_Q2K_U96_CTRL_BITS_WEIGHT_MEMORY_ODD_DATA 64

