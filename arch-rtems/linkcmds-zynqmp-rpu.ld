/*
 * Application linker script for the ZynqMP RPU lock-step BSP.
 *
 * Identical to the BSP's own linkcmds except that the DDR region is bounded
 * to 64 MB (0x40000000..0x44000000) instead of the BSP default of 1 GB.  The
 * RTEMS work area (workspace + C heap) fills the remainder of REGION_WORK, so
 * the BSP default hands the entire gigabyte of DDR to the heap; ION needs only
 * a few MB (4 MB PSM + 1 MB SDR working memory + 4 MB SDR heap + task stacks
 * and RTEMS objects).  Bounding DDR keeps the footprint deliberate and leaves
 * the DDR above 0x44000000 free for a non-cacheable shared-memory window in
 * Phase 3 (address to be agreed with the A53 device tree).
 *
 * The build wires this in with -Wl,-T only for the zynqmp_rpu_lock_step BSP.
 * INCLUDE linkcmds.armv4 (which pulls in linkcmds.base) resolves through the
 * BSP library search path (-B).
 */

MEMORY {
  ATCM : ORIGIN = 0x00000000, LENGTH = 0x00040000
  BTCM : ORIGIN = 0x00020000, LENGTH = 0x00000000
  DDR : ORIGIN = 0x40000000, LENGTH = 0x04000000
  NOCACHE : ORIGIN = 0x00000000, LENGTH = 0x00000000
  DEVPL : ORIGIN = 0x80000000, LENGTH = 0x40000000
  DEVPS : ORIGIN = 0xc0000000, LENGTH = 0x40000000
  OCM : ORIGIN = 0xfffc0000, LENGTH = 0x00040000
}

zynqmp_memory_atcm_begin = ORIGIN (ATCM);
zynqmp_memory_atcm_end = ORIGIN (ATCM) + LENGTH (ATCM);
zynqmp_memory_atcm_size = LENGTH (ATCM);

zynqmp_memory_btcm_begin = ORIGIN (BTCM);
zynqmp_memory_btcm_end = ORIGIN (BTCM) + LENGTH (BTCM);
zynqmp_memory_btcm_size = LENGTH (BTCM);

zynqmp_memory_ddr_begin = ORIGIN (DDR);
zynqmp_memory_ddr_end = ORIGIN (DDR) + LENGTH (DDR);
zynqmp_memory_ddr_size = LENGTH (DDR);

zynqmp_memory_nocache_begin = ORIGIN (NOCACHE);
zynqmp_memory_nocache_end = ORIGIN (NOCACHE) + LENGTH (NOCACHE);
zynqmp_memory_nocache_size = LENGTH (NOCACHE);

zynqmp_memory_devpl_begin = ORIGIN (DEVPL);
zynqmp_memory_devpl_end = ORIGIN (DEVPL) + LENGTH (DEVPL);
zynqmp_memory_devpl_size = LENGTH (DEVPL);

zynqmp_memory_devps_begin = ORIGIN (DEVPS);
zynqmp_memory_devps_end = ORIGIN (DEVPS) + LENGTH (DEVPS);
zynqmp_memory_devps_size = LENGTH (DEVPS);

zynqmp_memory_ocm_begin = ORIGIN (OCM);
zynqmp_memory_ocm_end = ORIGIN (OCM) + LENGTH (OCM);
zynqmp_memory_ocm_size = LENGTH (OCM);

REGION_ALIAS ("REGION_START", ATCM);
REGION_ALIAS ("REGION_VECTOR", ATCM);
REGION_ALIAS ("REGION_TEXT", DDR);
REGION_ALIAS ("REGION_TEXT_LOAD", DDR);
REGION_ALIAS ("REGION_RODATA", DDR);
REGION_ALIAS ("REGION_RODATA_LOAD", DDR);
REGION_ALIAS ("REGION_DATA", DDR);
REGION_ALIAS ("REGION_DATA_LOAD", DDR);
REGION_ALIAS ("REGION_FAST_TEXT", ATCM);
REGION_ALIAS ("REGION_FAST_TEXT_LOAD", ATCM);
REGION_ALIAS ("REGION_FAST_DATA", ATCM);
REGION_ALIAS ("REGION_FAST_DATA_LOAD", ATCM);
REGION_ALIAS ("REGION_BSS", DDR);
REGION_ALIAS ("REGION_WORK", DDR);
REGION_ALIAS ("REGION_STACK", ATCM);
REGION_ALIAS ("REGION_NOCACHE", NOCACHE);
REGION_ALIAS ("REGION_NOCACHE_LOAD", NOCACHE);

bsp_stack_abt_size = DEFINED (bsp_stack_abt_size) ? bsp_stack_abt_size : 1024;

bsp_vector_table_in_start_section = 1;

/*
 * Please note that the OCM may be also used by bootloaders or the
 * ARM Trusted Firmware (ATF).  You have to make sure that the OCM is shared
 * without conflicts.
 */
SECTIONS {
  .ocm : {
    *(SORT(.ocm*));
  } > OCM AT > OCM
}

INCLUDE linkcmds.armv4
