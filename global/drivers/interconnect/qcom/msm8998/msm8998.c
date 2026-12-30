// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm MSM8998 Network-on-Chip (NoC) SMD-RPM interconnect driver
 *
 * Topology extracted from stock MSM8998/QX1000 ad-hoc-bus devicetree.
 */

#include <linux/device.h>
#include <linux/interconnect-provider.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <dt-bindings/interconnect/qcom,msm8998.h>

#include "icc-rpm.h"

/* Globally unique node IDs for icc_node_create() / icc_link_create() */
enum msm8998_icc_id {
	ID_MSM8998_MASTER_BLSP_2 = 1,
	ID_MSM8998_MASTER_PCIE_0 = 2,
	ID_MSM8998_MASTER_UFS = 3,
	ID_MSM8998_MASTER_USB3 = 4,
	ID_MSM8998_SLAVE_A1NOC_SNOC = 5,
	ID_MSM8998_MASTER_BLSP_1 = 6,
	ID_MSM8998_MASTER_CNOC_A2NOC = 7,
	ID_MSM8998_MASTER_CR_VIRT_A2NOC = 8,
	ID_MSM8998_MASTER_CRYPTO_C0 = 9,
	ID_MSM8998_MASTER_IPA = 10,
	ID_MSM8998_MASTER_SDCC_2 = 11,
	ID_MSM8998_MASTER_SDCC_4 = 12,
	ID_MSM8998_MASTER_TSIF = 13,
	ID_MSM8998_SLAVE_A2NOC_SNOC = 14,
	ID_MSM8998_SLAVE_CR_VIRT_A2NOC = 15,
	ID_MSM8998_MASTER_GNOC_BIMC = 16,
	ID_MSM8998_MASTER_MNOC_BIMC = 17,
	ID_MSM8998_MASTER_OXILI = 18,
	ID_MSM8998_MASTER_SNOC_BIMC = 19,
	ID_MSM8998_SLAVE_BIMC_SNOC_0 = 20,
	ID_MSM8998_SLAVE_BIMC_SNOC_1 = 21,
	ID_MSM8998_SLAVE_EBI = 22,
	ID_MSM8998_SLAVE_HMSS_L3 = 23,
	ID_MSM8998_MASTER_QDSS_DAP = 24,
	ID_MSM8998_MASTER_SNOC_CNOC = 25,
	ID_MSM8998_SLAVE_A1NOC_CFG = 26,
	ID_MSM8998_SLAVE_A1NOC_SMMU_CFG = 27,
	ID_MSM8998_SLAVE_A2NOC_CFG = 28,
	ID_MSM8998_SLAVE_AHB2PHY = 29,
	ID_MSM8998_SLAVE_BIMC_CFG = 30,
	ID_MSM8998_SLAVE_BLSP_1 = 31,
	ID_MSM8998_SLAVE_BLSP_2 = 32,
	ID_MSM8998_SLAVE_CLK_CTL = 33,
	ID_MSM8998_SLAVE_CNOC_A2NOC = 34,
	ID_MSM8998_SLAVE_CNOC_MNOC_CFG = 35,
	ID_MSM8998_SLAVE_CNOC_MNOC_MMSS_CFG = 36,
	ID_MSM8998_SLAVE_GLM = 37,
	ID_MSM8998_SLAVE_GPUSS_CFG = 38,
	ID_MSM8998_SLAVE_IMEM_CFG = 39,
	ID_MSM8998_SLAVE_IPA = 40,
	ID_MSM8998_SLAVE_MESSAGE_RAM = 41,
	ID_MSM8998_SLAVE_MPM = 42,
	ID_MSM8998_SLAVE_MSS_CFG = 43,
	ID_MSM8998_SLAVE_PDM = 44,
	ID_MSM8998_SLAVE_PIMEM_CFG = 45,
	ID_MSM8998_SLAVE_PMIC_ARB = 46,
	ID_MSM8998_SLAVE_PRNG = 47,
	ID_MSM8998_SLAVE_QDSS_CFG = 48,
	ID_MSM8998_SLAVE_QM_CFG = 49,
	ID_MSM8998_SLAVE_SDCC_2 = 50,
	ID_MSM8998_SLAVE_SDCC_4 = 51,
	ID_MSM8998_SLAVE_SKL = 52,
	ID_MSM8998_SLAVE_SNOC_CFG = 53,
	ID_MSM8998_SLAVE_SPDM = 54,
	ID_MSM8998_SLAVE_SRVC_CNOC = 55,
	ID_MSM8998_SLAVE_SSC_CFG = 56,
	ID_MSM8998_SLAVE_TCSR = 57,
	ID_MSM8998_SLAVE_TLMM_EAST = 58,
	ID_MSM8998_SLAVE_TLMM_NORTH = 59,
	ID_MSM8998_SLAVE_TLMM_WEST = 60,
	ID_MSM8998_SLAVE_TSIF = 61,
	ID_MSM8998_SLAVE_UFS_CFG = 62,
	ID_MSM8998_SLAVE_USB3_0 = 63,
	ID_MSM8998_MASTER_APPS_PROC = 64,
	ID_MSM8998_SLAVE_GNOC_BIMC = 65,
	ID_MSM8998_MASTER_CNOC_MNOC_CFG = 66,
	ID_MSM8998_MASTER_CNOC_MNOC_MMSS_CFG = 67,
	ID_MSM8998_MASTER_CPP = 68,
	ID_MSM8998_MASTER_JPEG = 69,
	ID_MSM8998_MASTER_MDP_P0 = 70,
	ID_MSM8998_MASTER_MDP_P1 = 71,
	ID_MSM8998_MASTER_ROTATOR = 72,
	ID_MSM8998_MASTER_VENUS = 73,
	ID_MSM8998_MASTER_VENUS_VMEM = 74,
	ID_MSM8998_MASTER_VFE = 75,
	ID_MSM8998_SLAVE_CAMERA_CFG = 76,
	ID_MSM8998_SLAVE_CAMERA_THROTTLE_CFG = 77,
	ID_MSM8998_SLAVE_DISPLAY_CFG = 78,
	ID_MSM8998_SLAVE_DISPLAY_THROTTLE_CFG = 79,
	ID_MSM8998_SLAVE_MISC_CFG = 80,
	ID_MSM8998_SLAVE_MMSS_CLK_CFG = 81,
	ID_MSM8998_SLAVE_MMSS_CLK_XPU_CFG = 82,
	ID_MSM8998_SLAVE_MNOC_BIMC = 83,
	ID_MSM8998_SLAVE_SMMU_CFG = 84,
	ID_MSM8998_SLAVE_SRVC_MNOC = 85,
	ID_MSM8998_SLAVE_VENUS_CFG = 86,
	ID_MSM8998_SLAVE_VENUS_THROTTLE_CFG = 87,
	ID_MSM8998_SLAVE_VMEM = 88,
	ID_MSM8998_SLAVE_VMEM_CFG = 89,
	ID_MSM8998_MASTER_A1NOC_SNOC = 90,
	ID_MSM8998_MASTER_A2NOC_SNOC = 91,
	ID_MSM8998_MASTER_BIMC_SNOC_0 = 92,
	ID_MSM8998_MASTER_BIMC_SNOC_1 = 93,
	ID_MSM8998_MASTER_HMSS = 94,
	ID_MSM8998_MASTER_QDSS_BAM = 95,
	ID_MSM8998_MASTER_QDSS_ETR = 96,
	ID_MSM8998_MASTER_SNOC_CFG = 97,
	ID_MSM8998_SLAVE_HMSS = 98,
	ID_MSM8998_SLAVE_IMEM = 99,
	ID_MSM8998_SLAVE_LPASS = 100,
	ID_MSM8998_SLAVE_PCIE_0 = 101,
	ID_MSM8998_SLAVE_PIMEM = 102,
	ID_MSM8998_SLAVE_QDSS_STM = 103,
	ID_MSM8998_SLAVE_SNOC_BIMC = 104,
	ID_MSM8998_SLAVE_SNOC_CNOC = 105,
	ID_MSM8998_SLAVE_SRVC_SNOC = 106,
	ID_MSM8998_SLAVE_WLAN = 107,
};

/* A1NOC nodes */
static const u16 mas_blsp_2_links[] = {
	ID_MSM8998_SLAVE_A1NOC_SNOC,
};
static struct qcom_icc_node mas_blsp_2 = {
	.name = "mas_blsp_2",
	.id = ID_MSM8998_MASTER_BLSP_2,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 39,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_blsp_2_links),
	.links = mas_blsp_2_links,
};

static const u16 mas_pcie_0_links[] = {
	ID_MSM8998_SLAVE_A1NOC_SNOC,
};
static struct qcom_icc_node mas_pcie_0 = {
	.name = "mas_pcie_0",
	.id = ID_MSM8998_MASTER_PCIE_0,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 65,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_FIXED,
	.qos.areq_prio = 1,
	.qos.prio_level = 1,
	.qos.qos_port = 1,
	.num_links = ARRAY_SIZE(mas_pcie_0_links),
	.links = mas_pcie_0_links,
};

static const u16 mas_ufs_links[] = {
	ID_MSM8998_SLAVE_A1NOC_SNOC,
};
static struct qcom_icc_node mas_ufs = {
	.name = "mas_ufs",
	.id = ID_MSM8998_MASTER_UFS,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 68,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_FIXED,
	.qos.areq_prio = 1,
	.qos.prio_level = 1,
	.qos.qos_port = 0,
	.num_links = ARRAY_SIZE(mas_ufs_links),
	.links = mas_ufs_links,
};

static const u16 mas_usb3_links[] = {
	ID_MSM8998_SLAVE_A1NOC_SNOC,
};
static struct qcom_icc_node mas_usb3 = {
	.name = "mas_usb3",
	.id = ID_MSM8998_MASTER_USB3,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 32,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_FIXED,
	.qos.areq_prio = 1,
	.qos.prio_level = 1,
	.qos.qos_port = 2,
	.num_links = ARRAY_SIZE(mas_usb3_links),
	.links = mas_usb3_links,
};

static const u16 slv_a1noc_snoc_links[] = {
	ID_MSM8998_MASTER_A1NOC_SNOC,
};
static struct qcom_icc_node slv_a1noc_snoc = {
	.name = "slv_a1noc_snoc",
	.id = ID_MSM8998_SLAVE_A1NOC_SNOC,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 142,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(slv_a1noc_snoc_links),
	.links = slv_a1noc_snoc_links,
};

/* A2NOC nodes */
static const u16 mas_blsp_1_links[] = {
	ID_MSM8998_SLAVE_A2NOC_SNOC,
};
static struct qcom_icc_node mas_blsp_1 = {
	.name = "mas_blsp_1",
	.id = ID_MSM8998_MASTER_BLSP_1,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 41,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_blsp_1_links),
	.links = mas_blsp_1_links,
};

static const u16 mas_cnoc_a2noc_links[] = {
	ID_MSM8998_SLAVE_A2NOC_SNOC,
};
static struct qcom_icc_node mas_cnoc_a2noc = {
	.name = "mas_cnoc_a2noc",
	.id = ID_MSM8998_MASTER_CNOC_A2NOC,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 146,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_cnoc_a2noc_links),
	.links = mas_cnoc_a2noc_links,
};

static const u16 mas_cr_virt_a2noc_links[] = {
	ID_MSM8998_SLAVE_A2NOC_SNOC,
};
static struct qcom_icc_node mas_cr_virt_a2noc = {
	.name = "mas_cr_virt_a2noc",
	.id = ID_MSM8998_MASTER_CR_VIRT_A2NOC,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 145,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_cr_virt_a2noc_links),
	.links = mas_cr_virt_a2noc_links,
};

static const u16 mas_crypto_c0_links[] = {
	ID_MSM8998_SLAVE_CR_VIRT_A2NOC,
};
static struct qcom_icc_node mas_crypto_c0 = {
	.name = "mas_crypto_c0",
	.id = ID_MSM8998_MASTER_CRYPTO_C0,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 23,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_crypto_c0_links),
	.links = mas_crypto_c0_links,
};

static const u16 mas_ipa_links[] = {
	ID_MSM8998_SLAVE_A2NOC_SNOC,
};
static struct qcom_icc_node mas_ipa = {
	.name = "mas_ipa",
	.id = ID_MSM8998_MASTER_IPA,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 59,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_ipa_links),
	.links = mas_ipa_links,
};

static const u16 mas_sdcc_2_links[] = {
	ID_MSM8998_SLAVE_A2NOC_SNOC,
};
static struct qcom_icc_node mas_sdcc_2 = {
	.name = "mas_sdcc_2",
	.id = ID_MSM8998_MASTER_SDCC_2,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 35,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_sdcc_2_links),
	.links = mas_sdcc_2_links,
};

static const u16 mas_sdcc_4_links[] = {
	ID_MSM8998_SLAVE_A2NOC_SNOC,
};
static struct qcom_icc_node mas_sdcc_4 = {
	.name = "mas_sdcc_4",
	.id = ID_MSM8998_MASTER_SDCC_4,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 36,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_sdcc_4_links),
	.links = mas_sdcc_4_links,
};

static const u16 mas_tsif_links[] = {
	ID_MSM8998_SLAVE_A2NOC_SNOC,
};
static struct qcom_icc_node mas_tsif = {
	.name = "mas_tsif",
	.id = ID_MSM8998_MASTER_TSIF,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = 37,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_tsif_links),
	.links = mas_tsif_links,
};

static const u16 slv_a2noc_snoc_links[] = {
	ID_MSM8998_MASTER_A2NOC_SNOC,
};
static struct qcom_icc_node slv_a2noc_snoc = {
	.name = "slv_a2noc_snoc",
	.id = ID_MSM8998_SLAVE_A2NOC_SNOC,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 143,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(slv_a2noc_snoc_links),
	.links = slv_a2noc_snoc_links,
};

static const u16 slv_cr_virt_a2noc_links[] = {
	ID_MSM8998_MASTER_CR_VIRT_A2NOC,
};
static struct qcom_icc_node slv_cr_virt_a2noc = {
	.name = "slv_cr_virt_a2noc",
	.id = ID_MSM8998_SLAVE_CR_VIRT_A2NOC,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 207,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(slv_cr_virt_a2noc_links),
	.links = slv_cr_virt_a2noc_links,
};

/* BIMC nodes */
static const u16 mas_gnoc_bimc_links[] = {
	ID_MSM8998_SLAVE_EBI,
	ID_MSM8998_SLAVE_BIMC_SNOC_0,
};
static struct qcom_icc_node mas_gnoc_bimc = {
	.name = "mas_gnoc_bimc",
	.id = ID_MSM8998_MASTER_GNOC_BIMC,
	.channels = 2,
	.buswidth = 8,
	.mas_rpm_id = 144,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_FIXED,
	.qos.prio_level = 0,
	.qos.qos_port = 0,
	.num_links = ARRAY_SIZE(mas_gnoc_bimc_links),
	.links = mas_gnoc_bimc_links,
};

static const u16 mas_mnoc_bimc_links[] = {
	ID_MSM8998_SLAVE_BIMC_SNOC_1,
	ID_MSM8998_SLAVE_HMSS_L3,
	ID_MSM8998_SLAVE_EBI,
	ID_MSM8998_SLAVE_BIMC_SNOC_0,
};
static struct qcom_icc_node mas_mnoc_bimc = {
	.name = "mas_mnoc_bimc",
	.id = ID_MSM8998_MASTER_MNOC_BIMC,
	.channels = 2,
	.buswidth = 8,
	.mas_rpm_id = 2,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 2,
	.num_links = ARRAY_SIZE(mas_mnoc_bimc_links),
	.links = mas_mnoc_bimc_links,
};

static const u16 mas_oxili_links[] = {
	ID_MSM8998_SLAVE_BIMC_SNOC_1,
	ID_MSM8998_SLAVE_HMSS_L3,
	ID_MSM8998_SLAVE_EBI,
	ID_MSM8998_SLAVE_BIMC_SNOC_0,
};
static struct qcom_icc_node mas_oxili = {
	.name = "mas_oxili",
	.id = ID_MSM8998_MASTER_OXILI,
	.channels = 2,
	.buswidth = 8,
	.mas_rpm_id = 6,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 1,
	.num_links = ARRAY_SIZE(mas_oxili_links),
	.links = mas_oxili_links,
};

static const u16 mas_snoc_bimc_links[] = {
	ID_MSM8998_SLAVE_HMSS_L3,
	ID_MSM8998_SLAVE_EBI,
};
static struct qcom_icc_node mas_snoc_bimc = {
	.name = "mas_snoc_bimc",
	.id = ID_MSM8998_MASTER_SNOC_BIMC,
	.channels = 2,
	.buswidth = 8,
	.mas_rpm_id = 3,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_snoc_bimc_links),
	.links = mas_snoc_bimc_links,
};

static const u16 slv_bimc_snoc_0_links[] = {
	ID_MSM8998_MASTER_BIMC_SNOC_0,
};
static struct qcom_icc_node slv_bimc_snoc_0 = {
	.name = "slv_bimc_snoc_0",
	.id = ID_MSM8998_SLAVE_BIMC_SNOC_0,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 2,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(slv_bimc_snoc_0_links),
	.links = slv_bimc_snoc_0_links,
};

static const u16 slv_bimc_snoc_1_links[] = {
	ID_MSM8998_MASTER_BIMC_SNOC_1,
};
static struct qcom_icc_node slv_bimc_snoc_1 = {
	.name = "slv_bimc_snoc_1",
	.id = ID_MSM8998_SLAVE_BIMC_SNOC_1,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 138,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(slv_bimc_snoc_1_links),
	.links = slv_bimc_snoc_1_links,
};

static struct qcom_icc_node slv_ebi = {
	.name = "slv_ebi",
	.id = ID_MSM8998_SLAVE_EBI,
	.channels = 2,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 0,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
};

static struct qcom_icc_node slv_hmss_l3 = {
	.name = "slv_hmss_l3",
	.id = ID_MSM8998_SLAVE_HMSS_L3,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 160,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
};

/* CNOC nodes */
static const u16 mas_qdss_dap_links[] = {
	ID_MSM8998_SLAVE_SKL,
	ID_MSM8998_SLAVE_BLSP_2,
	ID_MSM8998_SLAVE_MESSAGE_RAM,
	ID_MSM8998_SLAVE_TLMM_WEST,
	ID_MSM8998_SLAVE_TSIF,
	ID_MSM8998_SLAVE_MPM,
	ID_MSM8998_SLAVE_BIMC_CFG,
	ID_MSM8998_SLAVE_TLMM_EAST,
	ID_MSM8998_SLAVE_SPDM,
	ID_MSM8998_SLAVE_PIMEM_CFG,
	ID_MSM8998_SLAVE_A1NOC_SMMU_CFG,
	ID_MSM8998_SLAVE_BLSP_1,
	ID_MSM8998_SLAVE_CLK_CTL,
	ID_MSM8998_SLAVE_PRNG,
	ID_MSM8998_SLAVE_USB3_0,
	ID_MSM8998_SLAVE_QDSS_CFG,
	ID_MSM8998_SLAVE_QM_CFG,
	ID_MSM8998_SLAVE_A2NOC_CFG,
	ID_MSM8998_SLAVE_PMIC_ARB,
	ID_MSM8998_SLAVE_UFS_CFG,
	ID_MSM8998_SLAVE_SRVC_CNOC,
	ID_MSM8998_SLAVE_AHB2PHY,
	ID_MSM8998_SLAVE_IPA,
	ID_MSM8998_SLAVE_GLM,
	ID_MSM8998_SLAVE_SNOC_CFG,
	ID_MSM8998_SLAVE_SDCC_2,
	ID_MSM8998_SLAVE_SDCC_4,
	ID_MSM8998_SLAVE_PDM,
	ID_MSM8998_SLAVE_CNOC_MNOC_MMSS_CFG,
	ID_MSM8998_SLAVE_CNOC_MNOC_CFG,
	ID_MSM8998_SLAVE_MSS_CFG,
	ID_MSM8998_SLAVE_IMEM_CFG,
	ID_MSM8998_SLAVE_A1NOC_CFG,
	ID_MSM8998_SLAVE_GPUSS_CFG,
	ID_MSM8998_SLAVE_SSC_CFG,
	ID_MSM8998_SLAVE_TCSR,
	ID_MSM8998_SLAVE_TLMM_NORTH,
	ID_MSM8998_SLAVE_CNOC_A2NOC,
};
static struct qcom_icc_node mas_qdss_dap = {
	.name = "mas_qdss_dap",
	.id = ID_MSM8998_MASTER_QDSS_DAP,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 49,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_qdss_dap_links),
	.links = mas_qdss_dap_links,
};

static const u16 mas_snoc_cnoc_links[] = {
	ID_MSM8998_SLAVE_SKL,
	ID_MSM8998_SLAVE_BLSP_2,
	ID_MSM8998_SLAVE_MESSAGE_RAM,
	ID_MSM8998_SLAVE_TLMM_WEST,
	ID_MSM8998_SLAVE_TSIF,
	ID_MSM8998_SLAVE_MPM,
	ID_MSM8998_SLAVE_BIMC_CFG,
	ID_MSM8998_SLAVE_TLMM_EAST,
	ID_MSM8998_SLAVE_SPDM,
	ID_MSM8998_SLAVE_PIMEM_CFG,
	ID_MSM8998_SLAVE_A1NOC_SMMU_CFG,
	ID_MSM8998_SLAVE_BLSP_1,
	ID_MSM8998_SLAVE_CLK_CTL,
	ID_MSM8998_SLAVE_PRNG,
	ID_MSM8998_SLAVE_USB3_0,
	ID_MSM8998_SLAVE_QDSS_CFG,
	ID_MSM8998_SLAVE_QM_CFG,
	ID_MSM8998_SLAVE_A2NOC_CFG,
	ID_MSM8998_SLAVE_PMIC_ARB,
	ID_MSM8998_SLAVE_UFS_CFG,
	ID_MSM8998_SLAVE_SRVC_CNOC,
	ID_MSM8998_SLAVE_AHB2PHY,
	ID_MSM8998_SLAVE_IPA,
	ID_MSM8998_SLAVE_GLM,
	ID_MSM8998_SLAVE_SNOC_CFG,
	ID_MSM8998_SLAVE_SSC_CFG,
	ID_MSM8998_SLAVE_SDCC_2,
	ID_MSM8998_SLAVE_SDCC_4,
	ID_MSM8998_SLAVE_PDM,
	ID_MSM8998_SLAVE_CNOC_MNOC_MMSS_CFG,
	ID_MSM8998_SLAVE_CNOC_MNOC_CFG,
	ID_MSM8998_SLAVE_MSS_CFG,
	ID_MSM8998_SLAVE_IMEM_CFG,
	ID_MSM8998_SLAVE_A1NOC_CFG,
	ID_MSM8998_SLAVE_GPUSS_CFG,
	ID_MSM8998_SLAVE_TCSR,
	ID_MSM8998_SLAVE_TLMM_NORTH,
};
static struct qcom_icc_node mas_snoc_cnoc = {
	.name = "mas_snoc_cnoc",
	.id = ID_MSM8998_MASTER_SNOC_CNOC,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 52,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_snoc_cnoc_links),
	.links = mas_snoc_cnoc_links,
};

static struct qcom_icc_node slv_a1noc_cfg = {
	.name = "slv_a1noc_cfg",
	.id = ID_MSM8998_SLAVE_A1NOC_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 147,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_a1noc_smmu_cfg = {
	.name = "slv_a1noc_smmu_cfg",
	.id = ID_MSM8998_SLAVE_A1NOC_SMMU_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 149,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_a2noc_cfg = {
	.name = "slv_a2noc_cfg",
	.id = ID_MSM8998_SLAVE_A2NOC_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 150,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_ahb2phy = {
	.name = "slv_ahb2phy",
	.id = ID_MSM8998_SLAVE_AHB2PHY,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 163,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_bimc_cfg = {
	.name = "slv_bimc_cfg",
	.id = ID_MSM8998_SLAVE_BIMC_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 56,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_blsp_1 = {
	.name = "slv_blsp_1",
	.id = ID_MSM8998_SLAVE_BLSP_1,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 39,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_blsp_2 = {
	.name = "slv_blsp_2",
	.id = ID_MSM8998_SLAVE_BLSP_2,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 37,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_clk_ctl = {
	.name = "slv_clk_ctl",
	.id = ID_MSM8998_SLAVE_CLK_CTL,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 47,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static const u16 slv_cnoc_a2noc_links[] = {
	ID_MSM8998_MASTER_CNOC_A2NOC,
};
static struct qcom_icc_node slv_cnoc_a2noc = {
	.name = "slv_cnoc_a2noc",
	.id = ID_MSM8998_SLAVE_CNOC_A2NOC,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 208,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(slv_cnoc_a2noc_links),
	.links = slv_cnoc_a2noc_links,
};

static const u16 slv_cnoc_mnoc_cfg_links[] = {
	ID_MSM8998_MASTER_CNOC_MNOC_CFG,
};
static struct qcom_icc_node slv_cnoc_mnoc_cfg = {
	.name = "slv_cnoc_mnoc_cfg",
	.id = ID_MSM8998_SLAVE_CNOC_MNOC_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 66,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(slv_cnoc_mnoc_cfg_links),
	.links = slv_cnoc_mnoc_cfg_links,
};

static const u16 slv_cnoc_mnoc_mmss_cfg_links[] = {
	ID_MSM8998_MASTER_CNOC_MNOC_MMSS_CFG,
};
static struct qcom_icc_node slv_cnoc_mnoc_mmss_cfg = {
	.name = "slv_cnoc_mnoc_mmss_cfg",
	.id = ID_MSM8998_SLAVE_CNOC_MNOC_MMSS_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 58,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(slv_cnoc_mnoc_mmss_cfg_links),
	.links = slv_cnoc_mnoc_mmss_cfg_links,
};

static struct qcom_icc_node slv_glm = {
	.name = "slv_glm",
	.id = ID_MSM8998_SLAVE_GLM,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 209,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_gpuss_cfg = {
	.name = "slv_gpuss_cfg",
	.id = ID_MSM8998_SLAVE_GPUSS_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 11,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_imem_cfg = {
	.name = "slv_imem_cfg",
	.id = ID_MSM8998_SLAVE_IMEM_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 54,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_ipa = {
	.name = "slv_ipa",
	.id = ID_MSM8998_SLAVE_IPA,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 183,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_message_ram = {
	.name = "slv_message_ram",
	.id = ID_MSM8998_SLAVE_MESSAGE_RAM,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 55,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_mpm = {
	.name = "slv_mpm",
	.id = ID_MSM8998_SLAVE_MPM,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 62,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_mss_cfg = {
	.name = "slv_mss_cfg",
	.id = ID_MSM8998_SLAVE_MSS_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 48,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_pdm = {
	.name = "slv_pdm",
	.id = ID_MSM8998_SLAVE_PDM,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 41,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_pimem_cfg = {
	.name = "slv_pimem_cfg",
	.id = ID_MSM8998_SLAVE_PIMEM_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 167,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_pmic_arb = {
	.name = "slv_pmic_arb",
	.id = ID_MSM8998_SLAVE_PMIC_ARB,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 59,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_prng = {
	.name = "slv_prng",
	.id = ID_MSM8998_SLAVE_PRNG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 44,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_qdss_cfg = {
	.name = "slv_qdss_cfg",
	.id = ID_MSM8998_SLAVE_QDSS_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 63,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_qm_cfg = {
	.name = "slv_qm_cfg",
	.id = ID_MSM8998_SLAVE_QM_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 212,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_sdcc_2 = {
	.name = "slv_sdcc_2",
	.id = ID_MSM8998_SLAVE_SDCC_2,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 33,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_sdcc_4 = {
	.name = "slv_sdcc_4",
	.id = ID_MSM8998_SLAVE_SDCC_4,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 34,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_skl = {
	.name = "slv_skl",
	.id = ID_MSM8998_SLAVE_SKL,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 196,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_snoc_cfg = {
	.name = "slv_snoc_cfg",
	.id = ID_MSM8998_SLAVE_SNOC_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 70,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_spdm = {
	.name = "slv_spdm",
	.id = ID_MSM8998_SLAVE_SPDM,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 60,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_srvc_cnoc = {
	.name = "slv_srvc_cnoc",
	.id = ID_MSM8998_SLAVE_SRVC_CNOC,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 76,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_ssc_cfg = {
	.name = "slv_ssc_cfg",
	.id = ID_MSM8998_SLAVE_SSC_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 177,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_tcsr = {
	.name = "slv_tcsr",
	.id = ID_MSM8998_SLAVE_TCSR,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 50,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_tlmm_east = {
	.name = "slv_tlmm_east",
	.id = ID_MSM8998_SLAVE_TLMM_EAST,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 213,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_tlmm_north = {
	.name = "slv_tlmm_north",
	.id = ID_MSM8998_SLAVE_TLMM_NORTH,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 214,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_tlmm_west = {
	.name = "slv_tlmm_west",
	.id = ID_MSM8998_SLAVE_TLMM_WEST,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 215,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_tsif = {
	.name = "slv_tsif",
	.id = ID_MSM8998_SLAVE_TSIF,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 35,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_ufs_cfg = {
	.name = "slv_ufs_cfg",
	.id = ID_MSM8998_SLAVE_UFS_CFG,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 92,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_usb3_0 = {
	.name = "slv_usb3_0",
	.id = ID_MSM8998_SLAVE_USB3_0,
	.channels = 1,
	.buswidth = 4,
	.mas_rpm_id = -1,
	.slv_rpm_id = 22,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

/* GNOC nodes */
static const u16 mas_apps_proc_links[] = {
	ID_MSM8998_SLAVE_GNOC_BIMC,
};
static struct qcom_icc_node mas_apps_proc = {
	.name = "mas_apps_proc",
	.id = ID_MSM8998_MASTER_APPS_PROC,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = 0,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_apps_proc_links),
	.links = mas_apps_proc_links,
};

static const u16 slv_gnoc_bimc_links[] = {
	ID_MSM8998_MASTER_GNOC_BIMC,
};
static struct qcom_icc_node slv_gnoc_bimc = {
	.name = "slv_gnoc_bimc",
	.id = ID_MSM8998_SLAVE_GNOC_BIMC,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = -1,
	.slv_rpm_id = 210,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(slv_gnoc_bimc_links),
	.links = slv_gnoc_bimc_links,
};

/* MNOC nodes */
static const u16 mas_cnoc_mnoc_cfg_links[] = {
	ID_MSM8998_SLAVE_SRVC_MNOC,
};
static struct qcom_icc_node mas_cnoc_mnoc_cfg = {
	.name = "mas_cnoc_mnoc_cfg",
	.id = ID_MSM8998_MASTER_CNOC_MNOC_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 5,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_cnoc_mnoc_cfg_links),
	.links = mas_cnoc_mnoc_cfg_links,
};

static const u16 mas_cnoc_mnoc_mmss_cfg_links[] = {
	ID_MSM8998_SLAVE_CAMERA_THROTTLE_CFG,
	ID_MSM8998_SLAVE_VENUS_CFG,
	ID_MSM8998_SLAVE_MISC_CFG,
	ID_MSM8998_SLAVE_CAMERA_CFG,
	ID_MSM8998_SLAVE_DISPLAY_THROTTLE_CFG,
	ID_MSM8998_SLAVE_VENUS_THROTTLE_CFG,
	ID_MSM8998_SLAVE_DISPLAY_CFG,
	ID_MSM8998_SLAVE_MMSS_CLK_CFG,
	ID_MSM8998_SLAVE_VMEM_CFG,
	ID_MSM8998_SLAVE_MMSS_CLK_XPU_CFG,
	ID_MSM8998_SLAVE_SMMU_CFG,
};
static struct qcom_icc_node mas_cnoc_mnoc_mmss_cfg = {
	.name = "mas_cnoc_mnoc_mmss_cfg",
	.id = ID_MSM8998_MASTER_CNOC_MNOC_MMSS_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = 4,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_cnoc_mnoc_mmss_cfg_links),
	.links = mas_cnoc_mnoc_mmss_cfg_links,
};

static const u16 mas_cpp_links[] = {
	ID_MSM8998_SLAVE_MNOC_BIMC,
};
static struct qcom_icc_node mas_cpp = {
	.name = "mas_cpp",
	.id = ID_MSM8998_MASTER_CPP,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = 115,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 5,
	.num_links = ARRAY_SIZE(mas_cpp_links),
	.links = mas_cpp_links,
};

static const u16 mas_jpeg_links[] = {
	ID_MSM8998_SLAVE_MNOC_BIMC,
};
static struct qcom_icc_node mas_jpeg = {
	.name = "mas_jpeg",
	.id = ID_MSM8998_MASTER_JPEG,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = 7,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 7,
	.num_links = ARRAY_SIZE(mas_jpeg_links),
	.links = mas_jpeg_links,
};

static const u16 mas_mdp_p0_links[] = {
	ID_MSM8998_SLAVE_MNOC_BIMC,
};
static struct qcom_icc_node mas_mdp_p0 = {
	.name = "mas_mdp_p0",
	.id = ID_MSM8998_MASTER_MDP_P0,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = 8,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 1,
	.num_links = ARRAY_SIZE(mas_mdp_p0_links),
	.links = mas_mdp_p0_links,
};

static const u16 mas_mdp_p1_links[] = {
	ID_MSM8998_SLAVE_MNOC_BIMC,
};
static struct qcom_icc_node mas_mdp_p1 = {
	.name = "mas_mdp_p1",
	.id = ID_MSM8998_MASTER_MDP_P1,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = 61,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 2,
	.num_links = ARRAY_SIZE(mas_mdp_p1_links),
	.links = mas_mdp_p1_links,
};

static const u16 mas_rotator_links[] = {
	ID_MSM8998_SLAVE_MNOC_BIMC,
};
static struct qcom_icc_node mas_rotator = {
	.name = "mas_rotator",
	.id = ID_MSM8998_MASTER_ROTATOR,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = 120,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 0,
	.num_links = ARRAY_SIZE(mas_rotator_links),
	.links = mas_rotator_links,
};

static const u16 mas_venus_links[] = {
	ID_MSM8998_SLAVE_MNOC_BIMC,
};
static struct qcom_icc_node mas_venus = {
	.name = "mas_venus",
	.id = ID_MSM8998_MASTER_VENUS,
	.channels = 2,
	.buswidth = 32,
	.mas_rpm_id = 9,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 3,
	.qos.aux_qos_port = 4,
	.num_links = ARRAY_SIZE(mas_venus_links),
	.links = mas_venus_links,
};

static const u16 mas_venus_vmem_links[] = {
	ID_MSM8998_SLAVE_VMEM,
};
static struct qcom_icc_node mas_venus_vmem = {
	.name = "mas_venus_vmem",
	.id = ID_MSM8998_MASTER_VENUS_VMEM,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = 121,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_venus_vmem_links),
	.links = mas_venus_vmem_links,
};

static const u16 mas_vfe_links[] = {
	ID_MSM8998_SLAVE_MNOC_BIMC,
};
static struct qcom_icc_node mas_vfe = {
	.name = "mas_vfe",
	.id = ID_MSM8998_MASTER_VFE,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = 11,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_BYPASS,
	.qos.qos_port = 6,
	.num_links = ARRAY_SIZE(mas_vfe_links),
	.links = mas_vfe_links,
};

static struct qcom_icc_node slv_camera_cfg = {
	.name = "slv_camera_cfg",
	.id = ID_MSM8998_SLAVE_CAMERA_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 3,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_camera_throttle_cfg = {
	.name = "slv_camera_throttle_cfg",
	.id = ID_MSM8998_SLAVE_CAMERA_THROTTLE_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 154,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_display_cfg = {
	.name = "slv_display_cfg",
	.id = ID_MSM8998_SLAVE_DISPLAY_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 4,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_display_throttle_cfg = {
	.name = "slv_display_throttle_cfg",
	.id = ID_MSM8998_SLAVE_DISPLAY_THROTTLE_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 156,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_misc_cfg = {
	.name = "slv_misc_cfg",
	.id = ID_MSM8998_SLAVE_MISC_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 8,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_mmss_clk_cfg = {
	.name = "slv_mmss_clk_cfg",
	.id = ID_MSM8998_SLAVE_MMSS_CLK_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 12,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_mmss_clk_xpu_cfg = {
	.name = "slv_mmss_clk_xpu_cfg",
	.id = ID_MSM8998_SLAVE_MMSS_CLK_XPU_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 13,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static const u16 slv_mnoc_bimc_links[] = {
	ID_MSM8998_MASTER_MNOC_BIMC,
};
static struct qcom_icc_node slv_mnoc_bimc = {
	.name = "slv_mnoc_bimc",
	.id = ID_MSM8998_SLAVE_MNOC_BIMC,
	.channels = 2,
	.buswidth = 32,
	.mas_rpm_id = -1,
	.slv_rpm_id = 16,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(slv_mnoc_bimc_links),
	.links = slv_mnoc_bimc_links,
};

static struct qcom_icc_node slv_smmu_cfg = {
	.name = "slv_smmu_cfg",
	.id = ID_MSM8998_SLAVE_SMMU_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 205,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_srvc_mnoc = {
	.name = "slv_srvc_mnoc",
	.id = ID_MSM8998_SLAVE_SRVC_MNOC,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 17,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_venus_cfg = {
	.name = "slv_venus_cfg",
	.id = ID_MSM8998_SLAVE_VENUS_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 10,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_venus_throttle_cfg = {
	.name = "slv_venus_throttle_cfg",
	.id = ID_MSM8998_SLAVE_VENUS_THROTTLE_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 178,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_vmem = {
	.name = "slv_vmem",
	.id = ID_MSM8998_SLAVE_VMEM,
	.channels = 1,
	.buswidth = 32,
	.mas_rpm_id = -1,
	.slv_rpm_id = 179,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_vmem_cfg = {
	.name = "slv_vmem_cfg",
	.id = ID_MSM8998_SLAVE_VMEM_CFG,
	.channels = 1,
	.buswidth = 8,
	.mas_rpm_id = -1,
	.slv_rpm_id = 180,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

/* SNOC nodes */
static const u16 mas_a1noc_snoc_links[] = {
	ID_MSM8998_SLAVE_PIMEM,
	ID_MSM8998_SLAVE_PCIE_0,
	ID_MSM8998_SLAVE_LPASS,
	ID_MSM8998_SLAVE_HMSS,
	ID_MSM8998_SLAVE_SNOC_BIMC,
	ID_MSM8998_SLAVE_SNOC_CNOC,
	ID_MSM8998_SLAVE_IMEM,
	ID_MSM8998_SLAVE_QDSS_STM,
};
static struct qcom_icc_node mas_a1noc_snoc = {
	.name = "mas_a1noc_snoc",
	.id = ID_MSM8998_MASTER_A1NOC_SNOC,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 111,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_a1noc_snoc_links),
	.links = mas_a1noc_snoc_links,
};

static const u16 mas_a2noc_snoc_links[] = {
	ID_MSM8998_SLAVE_PIMEM,
	ID_MSM8998_SLAVE_PCIE_0,
	ID_MSM8998_SLAVE_LPASS,
	ID_MSM8998_SLAVE_HMSS,
	ID_MSM8998_SLAVE_SNOC_BIMC,
	ID_MSM8998_SLAVE_WLAN,
	ID_MSM8998_SLAVE_SNOC_CNOC,
	ID_MSM8998_SLAVE_IMEM,
	ID_MSM8998_SLAVE_QDSS_STM,
};
static struct qcom_icc_node mas_a2noc_snoc = {
	.name = "mas_a2noc_snoc",
	.id = ID_MSM8998_MASTER_A2NOC_SNOC,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 112,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_a2noc_snoc_links),
	.links = mas_a2noc_snoc_links,
};

static const u16 mas_bimc_snoc_0_links[] = {
	ID_MSM8998_SLAVE_PIMEM,
	ID_MSM8998_SLAVE_LPASS,
	ID_MSM8998_SLAVE_HMSS,
	ID_MSM8998_SLAVE_WLAN,
	ID_MSM8998_SLAVE_SNOC_CNOC,
	ID_MSM8998_SLAVE_IMEM,
	ID_MSM8998_SLAVE_QDSS_STM,
};
static struct qcom_icc_node mas_bimc_snoc_0 = {
	.name = "mas_bimc_snoc_0",
	.id = ID_MSM8998_MASTER_BIMC_SNOC_0,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 21,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_bimc_snoc_0_links),
	.links = mas_bimc_snoc_0_links,
};

static const u16 mas_bimc_snoc_1_links[] = {
	ID_MSM8998_SLAVE_PCIE_0,
};
static struct qcom_icc_node mas_bimc_snoc_1 = {
	.name = "mas_bimc_snoc_1",
	.id = ID_MSM8998_MASTER_BIMC_SNOC_1,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 109,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
	.num_links = ARRAY_SIZE(mas_bimc_snoc_1_links),
	.links = mas_bimc_snoc_1_links,
};

static const u16 mas_hmss_links[] = {
	ID_MSM8998_SLAVE_PIMEM,
	ID_MSM8998_SLAVE_IMEM,
	ID_MSM8998_SLAVE_SNOC_BIMC,
};
static struct qcom_icc_node mas_hmss = {
	.name = "mas_hmss",
	.id = ID_MSM8998_MASTER_HMSS,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 118,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_FIXED,
	.qos.areq_prio = 1,
	.qos.prio_level = 1,
	.qos.qos_port = 3,
	.num_links = ARRAY_SIZE(mas_hmss_links),
	.links = mas_hmss_links,
};

static const u16 mas_qdss_bam_links[] = {
	ID_MSM8998_SLAVE_IMEM,
	ID_MSM8998_SLAVE_PIMEM,
	ID_MSM8998_SLAVE_SNOC_CNOC,
	ID_MSM8998_SLAVE_SNOC_BIMC,
};
static struct qcom_icc_node mas_qdss_bam = {
	.name = "mas_qdss_bam",
	.id = ID_MSM8998_MASTER_QDSS_BAM,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 19,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_FIXED,
	.qos.areq_prio = 1,
	.qos.prio_level = 1,
	.qos.qos_port = 1,
	.num_links = ARRAY_SIZE(mas_qdss_bam_links),
	.links = mas_qdss_bam_links,
};

static const u16 mas_qdss_etr_links[] = {
	ID_MSM8998_SLAVE_IMEM,
	ID_MSM8998_SLAVE_PIMEM,
	ID_MSM8998_SLAVE_SNOC_CNOC,
	ID_MSM8998_SLAVE_SNOC_BIMC,
};
static struct qcom_icc_node mas_qdss_etr = {
	.name = "mas_qdss_etr",
	.id = ID_MSM8998_MASTER_QDSS_ETR,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 31,
	.slv_rpm_id = -1,
	.qos.ap_owned = true,
	.qos.qos_mode = NOC_QOS_MODE_FIXED,
	.qos.areq_prio = 1,
	.qos.prio_level = 1,
	.qos.qos_port = 2,
	.num_links = ARRAY_SIZE(mas_qdss_etr_links),
	.links = mas_qdss_etr_links,
};

static const u16 mas_snoc_cfg_links[] = {
	ID_MSM8998_SLAVE_SRVC_SNOC,
};
static struct qcom_icc_node mas_snoc_cfg = {
	.name = "mas_snoc_cfg",
	.id = ID_MSM8998_MASTER_SNOC_CFG,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = 20,
	.slv_rpm_id = -1,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(mas_snoc_cfg_links),
	.links = mas_snoc_cfg_links,
};

static struct qcom_icc_node slv_hmss = {
	.name = "slv_hmss",
	.id = ID_MSM8998_SLAVE_HMSS,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 20,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_imem = {
	.name = "slv_imem",
	.id = ID_MSM8998_SLAVE_IMEM,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 26,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
};

static struct qcom_icc_node slv_lpass = {
	.name = "slv_lpass",
	.id = ID_MSM8998_SLAVE_LPASS,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 21,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_pcie_0 = {
	.name = "slv_pcie_0",
	.id = ID_MSM8998_SLAVE_PCIE_0,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 84,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.qos.ap_owned = true,
};

static struct qcom_icc_node slv_pimem = {
	.name = "slv_pimem",
	.id = ID_MSM8998_SLAVE_PIMEM,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 166,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
};

static struct qcom_icc_node slv_qdss_stm = {
	.name = "slv_qdss_stm",
	.id = ID_MSM8998_SLAVE_QDSS_STM,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 30,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
};

static const u16 slv_snoc_bimc_links[] = {
	ID_MSM8998_MASTER_SNOC_BIMC,
};
static struct qcom_icc_node slv_snoc_bimc = {
	.name = "slv_snoc_bimc",
	.id = ID_MSM8998_SLAVE_SNOC_BIMC,
	.channels = 2,
	.buswidth = 32,
	.mas_rpm_id = -1,
	.slv_rpm_id = 24,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(slv_snoc_bimc_links),
	.links = slv_snoc_bimc_links,
};

static const u16 slv_snoc_cnoc_links[] = {
	ID_MSM8998_MASTER_SNOC_CNOC,
};
static struct qcom_icc_node slv_snoc_cnoc = {
	.name = "slv_snoc_cnoc",
	.id = ID_MSM8998_SLAVE_SNOC_CNOC,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 25,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
	.num_links = ARRAY_SIZE(slv_snoc_cnoc_links),
	.links = slv_snoc_cnoc_links,
};

static struct qcom_icc_node slv_srvc_snoc = {
	.name = "slv_srvc_snoc",
	.id = ID_MSM8998_SLAVE_SRVC_SNOC,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 29,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
};

static struct qcom_icc_node slv_wlan = {
	.name = "slv_wlan",
	.id = ID_MSM8998_SLAVE_WLAN,
	.channels = 1,
	.buswidth = 16,
	.mas_rpm_id = -1,
	.slv_rpm_id = 206,
	.qos.qos_mode = NOC_QOS_MODE_INVALID,
};

static struct qcom_icc_node * const msm8998_a1noc_nodes[] = {
	[MSM8998_MASTER_BLSP_2] = &mas_blsp_2,
	[MSM8998_MASTER_PCIE_0] = &mas_pcie_0,
	[MSM8998_MASTER_UFS] = &mas_ufs,
	[MSM8998_MASTER_USB3] = &mas_usb3,
	[MSM8998_SLAVE_A1NOC_SNOC] = &slv_a1noc_snoc,
};

static const char * const a1noc_intf_clocks[] = {
	"ufs_axi",
	"aggre1_ufs_axi",
	"aggre1_usb3_axi",
};

static const struct regmap_config msm8998_a1noc_regmap_config = {
	.reg_bits	= 32,
	.reg_stride	= 4,
	.val_bits	= 32,
	.max_register	= 0x3000,
	.fast_io	= true,
};

static const struct qcom_icc_desc msm8998_a1noc = {
	.type = QCOM_ICC_NOC,
	.nodes = msm8998_a1noc_nodes,
	.num_nodes = ARRAY_SIZE(msm8998_a1noc_nodes),
	.bus_clk_desc = &aggre1_clk,
	.intf_clocks = a1noc_intf_clocks,
	.num_intf_clocks = ARRAY_SIZE(a1noc_intf_clocks),
	.regmap_cfg = &msm8998_a1noc_regmap_config,
	.keep_alive = true,
};

static struct qcom_icc_node * const msm8998_a2noc_nodes[] = {
	[MSM8998_MASTER_BLSP_1] = &mas_blsp_1,
	[MSM8998_MASTER_CNOC_A2NOC] = &mas_cnoc_a2noc,
	[MSM8998_MASTER_CR_VIRT_A2NOC] = &mas_cr_virt_a2noc,
	[MSM8998_MASTER_CRYPTO_C0] = &mas_crypto_c0,
	[MSM8998_MASTER_IPA] = &mas_ipa,
	[MSM8998_MASTER_SDCC_2] = &mas_sdcc_2,
	[MSM8998_MASTER_SDCC_4] = &mas_sdcc_4,
	[MSM8998_MASTER_TSIF] = &mas_tsif,
	[MSM8998_SLAVE_A2NOC_SNOC] = &slv_a2noc_snoc,
	[MSM8998_SLAVE_CR_VIRT_A2NOC] = &slv_cr_virt_a2noc,
};

static const struct qcom_icc_desc msm8998_a2noc = {
	.type = QCOM_ICC_NOC,
	.nodes = msm8998_a2noc_nodes,
	.num_nodes = ARRAY_SIZE(msm8998_a2noc_nodes),
	.bus_clk_desc = &aggre2_clk,
	.keep_alive = true,
};

static struct qcom_icc_node * const msm8998_bimc_nodes[] = {
	[MSM8998_MASTER_GNOC_BIMC] = &mas_gnoc_bimc,
	[MSM8998_MASTER_MNOC_BIMC] = &mas_mnoc_bimc,
	[MSM8998_MASTER_OXILI] = &mas_oxili,
	[MSM8998_MASTER_SNOC_BIMC] = &mas_snoc_bimc,
	[MSM8998_SLAVE_BIMC_SNOC_0] = &slv_bimc_snoc_0,
	[MSM8998_SLAVE_BIMC_SNOC_1] = &slv_bimc_snoc_1,
	[MSM8998_SLAVE_EBI] = &slv_ebi,
	[MSM8998_SLAVE_HMSS_L3] = &slv_hmss_l3,
};

static const struct regmap_config msm8998_bimc_regmap_config = {
	.reg_bits	= 32,
	.reg_stride	= 4,
	.val_bits	= 32,
	.max_register	= 0xfd00,
	.fast_io	= true,
};

static const struct qcom_icc_desc msm8998_bimc = {
	.type = QCOM_ICC_BIMC,
	.nodes = msm8998_bimc_nodes,
	.num_nodes = ARRAY_SIZE(msm8998_bimc_nodes),
	/*
	 * Do not scale bimc_clk directly via RPM yet: dropping BIMC/DDR from
	 * boot rate to 312.5 MHz during icc_sync_state() resets the SoC when
	 * wlanmdsp.mbn starts on MSS.
	 */
	.regmap_cfg = &msm8998_bimc_regmap_config,
	/*
	 * Start reg at 0x01008300 to avoid overlapping cpu_bwmon
	 * (0x01008000-0x010082ff); offset M_BKE_REG_BASE (0x300) back to 0.
	 */
	.qos_offset = -0x300,
	.ab_coeff = 153,
	.keep_alive = true,
};

static struct qcom_icc_node * const msm8998_cnoc_nodes[] = {
	[MSM8998_MASTER_QDSS_DAP] = &mas_qdss_dap,
	[MSM8998_MASTER_SNOC_CNOC] = &mas_snoc_cnoc,
	[MSM8998_SLAVE_A1NOC_CFG] = &slv_a1noc_cfg,
	[MSM8998_SLAVE_A1NOC_SMMU_CFG] = &slv_a1noc_smmu_cfg,
	[MSM8998_SLAVE_A2NOC_CFG] = &slv_a2noc_cfg,
	[MSM8998_SLAVE_AHB2PHY] = &slv_ahb2phy,
	[MSM8998_SLAVE_BIMC_CFG] = &slv_bimc_cfg,
	[MSM8998_SLAVE_BLSP_1] = &slv_blsp_1,
	[MSM8998_SLAVE_BLSP_2] = &slv_blsp_2,
	[MSM8998_SLAVE_CLK_CTL] = &slv_clk_ctl,
	[MSM8998_SLAVE_CNOC_A2NOC] = &slv_cnoc_a2noc,
	[MSM8998_SLAVE_CNOC_MNOC_CFG] = &slv_cnoc_mnoc_cfg,
	[MSM8998_SLAVE_CNOC_MNOC_MMSS_CFG] = &slv_cnoc_mnoc_mmss_cfg,
	[MSM8998_SLAVE_GLM] = &slv_glm,
	[MSM8998_SLAVE_GPUSS_CFG] = &slv_gpuss_cfg,
	[MSM8998_SLAVE_IMEM_CFG] = &slv_imem_cfg,
	[MSM8998_SLAVE_IPA] = &slv_ipa,
	[MSM8998_SLAVE_MESSAGE_RAM] = &slv_message_ram,
	[MSM8998_SLAVE_MPM] = &slv_mpm,
	[MSM8998_SLAVE_MSS_CFG] = &slv_mss_cfg,
	[MSM8998_SLAVE_PDM] = &slv_pdm,
	[MSM8998_SLAVE_PIMEM_CFG] = &slv_pimem_cfg,
	[MSM8998_SLAVE_PMIC_ARB] = &slv_pmic_arb,
	[MSM8998_SLAVE_PRNG] = &slv_prng,
	[MSM8998_SLAVE_QDSS_CFG] = &slv_qdss_cfg,
	[MSM8998_SLAVE_QM_CFG] = &slv_qm_cfg,
	[MSM8998_SLAVE_SDCC_2] = &slv_sdcc_2,
	[MSM8998_SLAVE_SDCC_4] = &slv_sdcc_4,
	[MSM8998_SLAVE_SKL] = &slv_skl,
	[MSM8998_SLAVE_SNOC_CFG] = &slv_snoc_cfg,
	[MSM8998_SLAVE_SPDM] = &slv_spdm,
	[MSM8998_SLAVE_SRVC_CNOC] = &slv_srvc_cnoc,
	[MSM8998_SLAVE_SSC_CFG] = &slv_ssc_cfg,
	[MSM8998_SLAVE_TCSR] = &slv_tcsr,
	[MSM8998_SLAVE_TLMM_EAST] = &slv_tlmm_east,
	[MSM8998_SLAVE_TLMM_NORTH] = &slv_tlmm_north,
	[MSM8998_SLAVE_TLMM_WEST] = &slv_tlmm_west,
	[MSM8998_SLAVE_TSIF] = &slv_tsif,
	[MSM8998_SLAVE_UFS_CFG] = &slv_ufs_cfg,
	[MSM8998_SLAVE_USB3_0] = &slv_usb3_0,
};

static const struct qcom_icc_desc msm8998_cnoc = {
	.type = QCOM_ICC_NOC,
	.nodes = msm8998_cnoc_nodes,
	.num_nodes = ARRAY_SIZE(msm8998_cnoc_nodes),
	.bus_clk_desc = &bus_2_clk,
	.keep_alive = true,
};

static struct qcom_icc_node * const msm8998_gnoc_nodes[] = {
	[MSM8998_MASTER_APPS_PROC] = &mas_apps_proc,
	[MSM8998_SLAVE_GNOC_BIMC] = &slv_gnoc_bimc,
};

static const struct qcom_icc_desc msm8998_gnoc = {
	.type = QCOM_ICC_NOC,
	.nodes = msm8998_gnoc_nodes,
	.num_nodes = ARRAY_SIZE(msm8998_gnoc_nodes),
	.keep_alive = true,
};

static struct qcom_icc_node * const msm8998_mnoc_nodes[] = {
	[MSM8998_MASTER_CNOC_MNOC_CFG] = &mas_cnoc_mnoc_cfg,
	[MSM8998_MASTER_CNOC_MNOC_MMSS_CFG] = &mas_cnoc_mnoc_mmss_cfg,
	[MSM8998_MASTER_CPP] = &mas_cpp,
	[MSM8998_MASTER_JPEG] = &mas_jpeg,
	[MSM8998_MASTER_MDP_P0] = &mas_mdp_p0,
	[MSM8998_MASTER_MDP_P1] = &mas_mdp_p1,
	[MSM8998_MASTER_ROTATOR] = &mas_rotator,
	[MSM8998_MASTER_VENUS] = &mas_venus,
	[MSM8998_MASTER_VENUS_VMEM] = &mas_venus_vmem,
	[MSM8998_MASTER_VFE] = &mas_vfe,
	[MSM8998_SLAVE_CAMERA_CFG] = &slv_camera_cfg,
	[MSM8998_SLAVE_CAMERA_THROTTLE_CFG] = &slv_camera_throttle_cfg,
	[MSM8998_SLAVE_DISPLAY_CFG] = &slv_display_cfg,
	[MSM8998_SLAVE_DISPLAY_THROTTLE_CFG] = &slv_display_throttle_cfg,
	[MSM8998_SLAVE_MISC_CFG] = &slv_misc_cfg,
	[MSM8998_SLAVE_MMSS_CLK_CFG] = &slv_mmss_clk_cfg,
	[MSM8998_SLAVE_MMSS_CLK_XPU_CFG] = &slv_mmss_clk_xpu_cfg,
	[MSM8998_SLAVE_MNOC_BIMC] = &slv_mnoc_bimc,
	[MSM8998_SLAVE_SMMU_CFG] = &slv_smmu_cfg,
	[MSM8998_SLAVE_SRVC_MNOC] = &slv_srvc_mnoc,
	[MSM8998_SLAVE_VENUS_CFG] = &slv_venus_cfg,
	[MSM8998_SLAVE_VENUS_THROTTLE_CFG] = &slv_venus_throttle_cfg,
	[MSM8998_SLAVE_VMEM] = &slv_vmem,
	[MSM8998_SLAVE_VMEM_CFG] = &slv_vmem_cfg,
};

static const char * const mnoc_intf_clocks[] = {
	"mnoc_ahb",
};

static const struct regmap_config msm8998_mnoc_regmap_config = {
	.reg_bits	= 32,
	.reg_stride	= 4,
	.val_bits	= 32,
	.max_register	= 0x8000,
	.fast_io	= true,
};

static const struct qcom_icc_desc msm8998_mnoc = {
	.type = QCOM_ICC_NOC,
	.nodes = msm8998_mnoc_nodes,
	.num_nodes = ARRAY_SIZE(msm8998_mnoc_nodes),
	.bus_clk_desc = &mmaxi_0_clk,
	.intf_clocks = mnoc_intf_clocks,
	.num_intf_clocks = ARRAY_SIZE(mnoc_intf_clocks),
	.regmap_cfg = &msm8998_mnoc_regmap_config,
	.ab_coeff = 153,
	.keep_alive = true,
};

static struct qcom_icc_node * const msm8998_snoc_nodes[] = {
	[MSM8998_MASTER_A1NOC_SNOC] = &mas_a1noc_snoc,
	[MSM8998_MASTER_A2NOC_SNOC] = &mas_a2noc_snoc,
	[MSM8998_MASTER_BIMC_SNOC_0] = &mas_bimc_snoc_0,
	[MSM8998_MASTER_BIMC_SNOC_1] = &mas_bimc_snoc_1,
	[MSM8998_MASTER_HMSS] = &mas_hmss,
	[MSM8998_MASTER_QDSS_BAM] = &mas_qdss_bam,
	[MSM8998_MASTER_QDSS_ETR] = &mas_qdss_etr,
	[MSM8998_MASTER_SNOC_CFG] = &mas_snoc_cfg,
	[MSM8998_SLAVE_HMSS] = &slv_hmss,
	[MSM8998_SLAVE_IMEM] = &slv_imem,
	[MSM8998_SLAVE_LPASS] = &slv_lpass,
	[MSM8998_SLAVE_PCIE_0] = &slv_pcie_0,
	[MSM8998_SLAVE_PIMEM] = &slv_pimem,
	[MSM8998_SLAVE_QDSS_STM] = &slv_qdss_stm,
	[MSM8998_SLAVE_SNOC_BIMC] = &slv_snoc_bimc,
	[MSM8998_SLAVE_SNOC_CNOC] = &slv_snoc_cnoc,
	[MSM8998_SLAVE_SRVC_SNOC] = &slv_srvc_snoc,
	[MSM8998_SLAVE_WLAN] = &slv_wlan,
};

static const struct regmap_config msm8998_snoc_regmap_config = {
	.reg_bits	= 32,
	.reg_stride	= 4,
	.val_bits	= 32,
	.max_register	= 0x40000,
	.fast_io	= true,
};

static const struct qcom_icc_desc msm8998_snoc = {
	.type = QCOM_ICC_NOC,
	.nodes = msm8998_snoc_nodes,
	.num_nodes = ARRAY_SIZE(msm8998_snoc_nodes),
	.bus_clk_desc = &bus_1_clk,
	.regmap_cfg = &msm8998_snoc_regmap_config,
	.qos_offset = 0x5000,
	.keep_alive = true,
};

static const struct of_device_id msm8998_noc_of_match[] = {
	{ .compatible = "qcom,msm8998-a1noc", .data = &msm8998_a1noc },
	{ .compatible = "qcom,msm8998-a2noc", .data = &msm8998_a2noc },
	{ .compatible = "qcom,msm8998-bimc", .data = &msm8998_bimc },
	{ .compatible = "qcom,msm8998-cnoc", .data = &msm8998_cnoc },
	{ .compatible = "qcom,msm8998-gnoc", .data = &msm8998_gnoc },
	{ .compatible = "qcom,msm8998-mnoc", .data = &msm8998_mnoc },
	{ .compatible = "qcom,msm8998-snoc", .data = &msm8998_snoc },
	{ }
};
MODULE_DEVICE_TABLE(of, msm8998_noc_of_match);

static struct platform_driver msm8998_noc_driver = {
	.probe = qnoc_probe,
	.remove = qnoc_remove,
	.driver = {
		.name = "qnoc-msm8998",
		.of_match_table = msm8998_noc_of_match,
		.sync_state = icc_sync_state,
	},
};
module_platform_driver(msm8998_noc_driver);
MODULE_DESCRIPTION("Qualcomm MSM8998 NoC interconnect driver");
MODULE_LICENSE("GPL");
