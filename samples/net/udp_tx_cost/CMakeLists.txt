# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(udp_tx_cost)

target_sources(app PRIVATE src/main.c)

# Run the TX path from fast code RAM, so that the measured cost does not
# depend on XIP flash cache misses. Code that runs before the boot copies the
# code to RAM must stay in flash: most of the arch layer (reset, z_prep_c(),
# arch_data_copy()), the SoC hooks and the SoC init files of the HAL. So:
# - whole libraries: the sender, the IP stack, net_buf, the Ethernet L2 and
#   driver, the kernel and the system timer driver;
# - from the Cortex-M arch layer only the interrupt entry and exit and the
#   context switch (PendSV);
# - from hal_nxp only the SDK ENET driver.
# memcpy() and memset() of this build come from assembly files of hal_nxp
# with a plain .text section, which the code relocation does not move: they
# stay in flash (small and called for each datagram, so they stay in the
# I-cache).
if(CONFIG_UDP_TX_COST_CODE_RELOCATE)
  set(code_ram "${CONFIG_UDP_TX_COST_CODE_RAM_NAME}_TEXT")
  foreach(lib app subsys__net__ip subsys__net subsys__net__l2__ethernet drivers__ethernet
              lib__net_buf kernel drivers__timer)
    zephyr_code_relocate(LIBRARY ${lib} LOCATION ${code_ram} NOKEEP)
  endforeach()
  if(CONFIG_CPU_CORTEX_M)
    zephyr_code_relocate(FILES
      ${ZEPHYR_BASE}/arch/arm/core/cortex_m/isr_wrapper.c
      ${ZEPHYR_BASE}/arch/arm/core/cortex_m/exc_exit.c
      ${ZEPHYR_BASE}/arch/arm/core/cortex_m/swap_helper.S
      LOCATION ${code_ram} NOKEEP)
  endif()
  if(CONFIG_ETH_NXP_ENET)
    zephyr_code_relocate(FILES
      ${ZEPHYR_HAL_NXP_MODULE_DIR}/mcux/mcux-sdk-ng/drivers/enet/fsl_enet.c
      LOCATION ${code_ram} NOKEEP)
  endif()
endif()
