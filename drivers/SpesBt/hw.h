/*
 * Redmi Note 11 (spes, SM6225 "khaje") Bluetooth (WCN3990) hardware addresses.
 * Sources:
 *   - spes.dts (/soc/bt_wcn3990, /soc/qcom,qup_uart@4a8c000)
 *   - drivers/pinctrl/qcom/pinctrl-khaje.c (GPIOs 8..11, 87 on EAST tile)
 *   - drivers/clk/qcom/gcc-khaje.c (gcc_qupv3_wrap0_s3_clk / _src)
 *   - drivers/tty/serial/msm_geni_serial.c + spes-stock_defconfig (HALF_SAMPLING=y -> 16x)
 *   - drivers/bluetooth/hci_qca.c + btqca.c / btqca.h
 */
#pragma once

/* ---- TLMM (pinctrl) ---------------------------------------------------- */
#define TLMM_BASE                0x00400000ULL
#define TLMM_TILE_EAST           0x00900000ULL
#define TLMM_PIN_STRIDE          0x1000ULL
#define TLMM_PIN_PA(tile, pin)   (TLMM_BASE + (tile) + (ULONGLONG)(pin) * TLMM_PIN_STRIDE)

#define TLMM_CTL                 0x0      /* pull[1:0] func[5:2] drv[8:6] oe[9] */
#define TLMM_IO                  0x4      /* in[0] out[1] */
#define TLMM_EGPIO_PRESENT       (1u << 11)
#define TLMM_EGPIO_ENABLE        (1u << 12)
#define TLMM_PULL_NONE           0
#define TLMM_PULL_DOWN           1
#define TLMM_PULL_UP             3
#define TLMM_DRV_MA(ma)          (((ma) / 2) - 1)

/* QUP0 SE3 4-wire UART pins (pinctrl-khaje.c: EAST, func 1 = qup3) */
#define BT_PIN_CTS               8
#define BT_PIN_RTS               9
#define BT_PIN_TX                10
#define BT_PIN_RX                11
#define BT_PIN_QUP3_FUNC         1
#define BT_PIN_SW_CTRL           87       /* EAST, gpio input (bt-sw-ctrl-gpio) */

/* ---- GCC (gcc-khaje.c) ------------------------------------------------- */
#define GCC_BASE                 0x01400000ULL
#define GCC_APCS_VOTE_REG        0x7900C
#define GCC_QUP0_M_AHB_BIT       6
#define GCC_QUP0_S_AHB_BIT       7
#define GCC_QUP0_CORE_BIT        8
#define GCC_QUP0_CORE2X_BIT      9
#define GCC_QUP0_S3_BIT          13       /* gcc_qupv3_wrap0_s3_clk */
#define GCC_QUP0_S3_CBCR         0x1F4D4
#define GCC_QUP0_S3_RCG_CMD      0x1F4D8  /* +0x00 CMD, +0x04 CFG, +0x08 M, +0x0C N, +0x10 D */
#define GCC_RCG_CMD_UPDATE       (1u << 0)
#define GCC_RCG_CFG_OFF          0x04
#define GCC_RCG_M_OFF            0x08
#define GCC_RCG_N_OFF            0x0C
#define GCC_RCG_D_OFF            0x10
#define GCC_RCG_CMD_DFSR_OFF     0x14
#define GCC_RCG_DFS_EN           (1u << 0)
#define GCC_RCG_PERF_DFSR(l)     (0x1C + 4u * (l))
#define GCC_RCG_PERF_M_DFSR(l)   (0x5C + 4u * (l))
#define GCC_RCG_PERF_N_DFSR(l)   (0x9C + 4u * (l))
#define GCC_CBCR_CLK_OFF         (1u << 31)

/* gcc_parent_map_1: BI_TCXO = 0 (19.2 MHz), GPLL0_OUT_EVEN = 2 (300 MHz) */
#define GCC_SRC_BI_TCXO          0
#define GCC_SRC_GPLL0_OUT_EVEN   2
#define GCC_RCG_MODE_DUAL_EDGE   2

/* ---- QUPv3 GENI SE3 UART (0x04A8C000, size 0x4000) --------------------- */
#define QUP0_SE3_BASE            0x04A8C000ULL
#define GENI_SE_SIZE             0x4000

#define GENI_FORCE_DEFAULT_REG   0x020
#define GENI_OUTPUT_CTRL         0x024
#define GENI_CGC_CTRL            0x028
#define SE_GENI_STATUS           0x040
#define GENI_SER_M_CLK_CFG       0x048
#define GENI_SER_S_CLK_CFG       0x04C
#define GENI_FW_REVISION_RO      0x068
#define SE_GENI_CLK_SEL          0x07C
#define SE_GENI_DFS_IF_CFG       0x080
#define SE_UART_LOOPBACK_CFG     0x22C
#define SE_GENI_BYTE_GRAN        0x254
#define SE_GENI_DMA_MODE_EN      0x258
#define SE_UART_TX_TRANS_CFG     0x25C
#define SE_GENI_TX_PACKING_CFG0  0x260
#define SE_GENI_TX_PACKING_CFG1  0x264
#define SE_UART_TX_WORD_LEN      0x268
#define SE_UART_TX_STOP_BIT_LEN  0x26C
#define SE_UART_TX_TRANS_LEN     0x270
#define SE_UART_RX_TRANS_CFG     0x280
#define SE_GENI_RX_PACKING_CFG0  0x284
#define SE_GENI_RX_PACKING_CFG1  0x288
#define SE_UART_RX_WORD_LEN      0x28C
#define SE_UART_RX_STALE_CNT     0x294
#define SE_UART_TX_PARITY_CFG    0x2A4
#define SE_UART_RX_PARITY_CFG    0x2A8
#define SE_UART_MANUAL_RFR       0x2AC
#define SE_GENI_M_CMD0           0x600
#define SE_GENI_M_CMD_CTRL_REG   0x604
#define SE_GENI_M_IRQ_STATUS     0x610
#define SE_GENI_M_IRQ_EN         0x614
#define SE_GENI_M_IRQ_CLEAR      0x618
#define SE_GENI_S_CMD0           0x630
#define SE_GENI_S_CMD_CTRL_REG   0x634
#define SE_GENI_S_IRQ_STATUS     0x640
#define SE_GENI_S_IRQ_EN         0x644
#define SE_GENI_S_IRQ_CLEAR      0x648
#define SE_GENI_TX_FIFOn         0x700
#define SE_GENI_RX_FIFOn         0x780
#define SE_GENI_TX_FIFO_STATUS   0x800
#define SE_GENI_RX_FIFO_STATUS   0x804
#define SE_GENI_TX_WATERMARK_REG 0x80C
#define SE_GENI_RX_WATERMARK_REG 0x810
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814
#define SE_GENI_IOS              0x908
#define SE_DMA_TX_IRQ_CLR        0xC44
#define SE_DMA_RX_IRQ_CLR        0xD44
#define SE_GSI_EVENT_EN          0xE18
#define SE_IRQ_EN                0xE1C
#define SE_HW_PARAM_0            0xE24
#define SE_HW_PARAM_1            0xE28

#define GENI_PROTO_UART          2
#define M_GENI_CMD_ACTIVE        (1u << 0)
#define S_GENI_CMD_ACTIVE        (1u << 12)
#define M_GENI_CMD_ABORT         (1u << 1)
#define M_GENI_CMD_CANCEL        (1u << 2)
#define S_GENI_CMD_ABORT         (1u << 1)
#define S_GENI_CMD_CANCEL        (1u << 2)

#define M_CMD_DONE_EN            (1u << 0)
#define M_CMD_CANCEL_EN          (1u << 4)
#define M_CMD_ABORT_EN           (1u << 5)
#define S_CMD_DONE_EN            (1u << 0)
#define S_CMD_CANCEL_EN          (1u << 4)
#define S_CMD_ABORT_EN           (1u << 5)
#define S_RX_FIFO_WATERMARK_EN   (1u << 26)
#define S_RX_FIFO_LAST_EN        (1u << 27)

#define UART_TX_PAR_EN           (1u << 0)
#define UART_CTS_MASK            (1u << 1)
#define UART_MANUAL_RFR_EN       (1u << 31)
#define UART_RFR_NOT_READY       (1u << 1)
#define UART_START_TX            0x1u
#define UART_START_READ          0x1u
#define M_OPCODE_SHIFT           27
#define S_OPCODE_SHIFT           27

#define TX_FIFO_WC_MASK          0x0FFFFFFFu
#define RX_FIFO_WC_MASK          0x01FFFFFFu
#define RX_LAST                  (1u << 31)
#define RX_LAST_BYTE_VALID_SHIFT 28
#define RX_LAST_BYTE_VALID_MASK  (0x7u << 28)

/* spes-stock_defconfig: CONFIG_SERIAL_MSM_GENI_HALF_SAMPLING=y -> 16x */
#define UART_OVERSAMPLING        16u

/* ---- WCN3990 / QCA HCI EDL constants (btqca.h, hci_qca.c) -------------- */
#define HCI_PKT_CMD              0x01
#define HCI_PKT_ACL              0x02
#define HCI_PKT_SCO              0x03
#define HCI_PKT_EVT              0x04

/* QCA In-Band Sleep (IBS) bytes (handled gracefully if ever seen) */
#define QCA_IBS_WAKE_IND         0xFD
#define QCA_IBS_WAKE_ACK         0xFC
#define QCA_IBS_SLEEP_IND        0xFE

#define QCA_WCN3990_POWERON_PULSE  0xFC
#define QCA_WCN3990_POWEROFF_PULSE 0xC0

#define EDL_PATCH_CMD_OPCODE     0xFC00
#define EDL_SET_BAUDRATE_OPCODE  0xFC48
#define EDL_NVM_ACCESS_OPCODE    0xFC0B
#define HCI_OP_RESET             0x0C03

#define EDL_PATCH_VER_REQ_CMD    0x19
#define EDL_PATCH_TLV_REQ_CMD    0x1E
#define EDL_NVM_ACCESS_SET_REQ   0x01
#define MAX_SIZE_PER_TLV_SEGMENT 243

#define EDL_CMD_REQ_RES_EVT      0x00
#define EDL_APP_VER_RES_EVT      0x02
#define EDL_TLV_DNLD_RES_EVT     0x04

#define EDL_TAG_ID_BD_ADDR       2
#define EDL_TAG_ID_HCI           17
#define EDL_TAG_ID_DEEP_SLEEP    27

#define QCA_BAUDRATE_115200      0
#define QCA_BAUDRATE_1000000     11
#define QCA_BAUDRATE_2000000     13
#define QCA_BAUDRATE_3000000     14
#define QCA_BAUDRATE_3200000     17

#define QCA_SKIP_EVT_NONE        0
#define QCA_SKIP_EVT_VSE         1
#define QCA_SKIP_EVT_CC          2
#define QCA_SKIP_EVT_VSE_CC      3
