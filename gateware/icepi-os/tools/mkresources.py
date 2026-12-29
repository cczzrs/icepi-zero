#!/usr/bin/env python3
"""从构建日志和 LiteX 生成的 csr.json 得到"硬件资源"页的固定数据。

用法：python3 tools/mkresources.py build/build.log build/csr.json VERSION > resources.h
"""

import json
import re
import sys

log = open(sys.argv[1]).read()
soc = json.load(open(sys.argv[2]))


def used(name):
    return "%s / %s" % re.search(name + r":\s+(\d+)/\s*(\d+)", log).groups()


print(f'''#define RES_VERSION "{open(sys.argv[3]).read().strip()}"
#define RES_CLOCK_MHZ {soc["constants"]["config_clock_frequency"]//1000000}
#define RES_SDRAM_MB {soc["memories"]["main_ram"]["size"] >> 20}
#define RES_FLASH_MB {soc["memories"]["spiflash"]["size"] >> 20}
#define RES_LUT "{used("Total LUT4s")}"
#define RES_FF "{used("Total DFFs")}"
#define RES_BRAM "{used("DP16KD")}"''')
