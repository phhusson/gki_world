// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>

extern int fimc_is_core_mod_init(void);
extern int fimc_is_spi_mod_init(void);
extern int fimc_is_sensor_init(void);
extern int is_sock_init(void);
extern int fimc_is_ak737x_mod_init(void);
extern int fimc_is_ois_mcu_mod_init(void);
extern int sensor_cis_2l4_init(void);
extern int sensor_cis_3j1_init(void);
extern int sensor_cis_3p9_init(void);
extern int fimc_is_sensor_module_2l4_init(void);
extern int fimc_is_sensor_module_3j1_init(void);
extern int fimc_is_sensor_module_3p9_init(void);
extern int sensor_flash_s2mpb02_init(void);
extern int sensor_paf_pdp_init(void);

static int __init fimc_is_mod_init(void)
{
	fimc_is_core_mod_init();
	fimc_is_spi_mod_init();
	fimc_is_sensor_init();
	is_sock_init();
	fimc_is_ak737x_mod_init();
	fimc_is_ois_mcu_mod_init();
	sensor_cis_2l4_init();
	sensor_cis_3j1_init();
	sensor_cis_3p9_init();
	fimc_is_sensor_module_2l4_init();
	fimc_is_sensor_module_3j1_init();
	fimc_is_sensor_module_3p9_init();
	sensor_flash_s2mpb02_init();
	sensor_paf_pdp_init();
	return 0;
}
module_init(fimc_is_mod_init);
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
