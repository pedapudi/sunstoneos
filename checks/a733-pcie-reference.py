#!/usr/bin/env python3
"""Compare the PCIe PHY table of the OS service with the vendor's executed helper, and the BLDO2 getter with U-Boot's.

The vendor's sunxi_cadence_phy_pcie_internal_100m_init runs from the pinned kernel source on modeled registers and prints
every write. The table that apps/os/pcie.c writes (drivers/pci/a733_pcie_phy_table.c, replaced bits and plain writes as
that service applies them) is printed in the same form; the two traces must be equal in order, width and value. The U-Boot
BLDO2 getter runs for the three supported boundary selectors.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
from harness import environment
GATE_RUNS = [
    ['{cache}/sources/pcie/kernel', '{cache}/sources/u-boot-orangepi-b791be842935b27268ae3d00e943a9075495f30a', '{output}'],
]


def block(text, pattern):
    start = re.search(pattern, text).start()
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("kernel", type=Path, help="Pinned cached kernel source root")
parser.add_argument("uboot", type=Path, help="Pinned cached U-Boot root")
parser.add_argument("evidence", type=Path, help="New immutable evidence directory")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
out = args.evidence.resolve()
out.mkdir(parents=True, exist_ok=False)
compiler = Path(shutil.which("clang-21")).resolve()
table_path = root / "drivers/pci/a733_pcie_phy_table.c"
phy_path = args.kernel / "bsp/drivers/phy/sunxi-cadence-combophy.c"
pmic_path = args.uboot / "drivers/sunxi_power/pmu_axp8191.c"
pmic_header = args.uboot / "include/sunxi_power/pmu_axp8191.h"
paths = {Path(__file__).resolve(), table_path, root / "include/a733_pcie_phy.h", phy_path, pmic_path, pmic_header, compiler}
inputs = {}
for path in sorted(paths):
    data = path.read_bytes()
    inputs[str(path)] = hashlib.sha256(data).hexdigest()
    target = out / "inputs" / str(path).lstrip("/")
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data)
(out / "inputs.json").write_text(json.dumps(inputs, indent=2) + "\n")
commands = []


def run(command):
    result = subprocess.run([str(x) for x in command], text=True, capture_output=True, env=environment())
    commands.append({"command": [str(x) for x in command], "exit": result.returncode,
                     "stdout": result.stdout, "stderr": result.stderr})
    (out / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
    if result.returncode:
        raise RuntimeError(result.stdout + result.stderr)
    return result.stdout


# Execute the actual PHY function from the pinned kernel.
phy = phy_path.read_text()
source = phy[:phy.index("#include")]
source += r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define BIT(n) (1u<<(n))
struct cell {uintptr_t a;u32 value;} cells[256];
unsigned count;
static u32 *word(uintptr_t a){for(unsigned i=0;i<count;++i)if(cells[i].a==a)return &cells[i].value;
 assert(count<256);cells[count].a=a;return &cells[count++].value;}
static u32 readl(const void *p){uintptr_t a=(uintptr_t)p;if(a==0x06c02900)return 1;return *word(a);}
static u32 readw(const void *p){uintptr_t a=(uintptr_t)p;return (*word(a&~3ul)>>((a&3)*8))&65535;}
static void writel(u32 v,void *p){uintptr_t a=(uintptr_t)p;*word(a)=v;printf("%08lx 4 %08x\n",a,v);}
static void writew(u32 v,void *p){uintptr_t a=(uintptr_t)p;u32 *w=word(a&~3ul);unsigned s=(a&3)*8;
 *w=(*w&~(65535u<<s))|(v<<s);printf("%08lx 2 %08x\n",a,v);}
static void udelay(unsigned us){assert(us==100);}
struct sunxi_cadence_combophy {void *top_reg,*phy_reg;};
struct sunxi_cadence_phy {struct sunxi_cadence_combophy *combo1;};
'''
source += "\n" + block(phy, r"static void sunxi_cadence_phy_pcie_internal_100m_init\(")
source += r'''
int main(void){struct sunxi_cadence_combophy lane={(void *)0x06c02000,(void *)0x06ca0000};
 struct sunxi_cadence_phy phy={&lane};sunxi_cadence_phy_pcie_internal_100m_init(&phy);return 0;}
'''
(out / "reference.c").write_text(source)
run([compiler, "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", out / "reference.c", "-o", out / "reference"])
reference = run([out / "reference"])

# The service's table on the same modeled registers, applied as apps/os/pcie.c phy_write applies each entry.
(out / "table-trace.c").write_text(r'''
#include <assert.h>
#include <stdio.h>
#include "a733_pcie_phy.h"
static struct {uintptr_t a;uint32_t v;} cells[256];
static unsigned count;
static uint32_t *word(uintptr_t a){for(unsigned i=0;i<count;++i)if(cells[i].a==a)return &cells[i].v;
 assert(count<256);cells[count].a=a;return &cells[count++].v;}
static void apply(const struct a733_pcie_phy_step *s)
{
    uint32_t *w=word(s->address&~3ul);unsigned shift=s->width==2?(s->address&3)*8:0;
    uint32_t field=s->width==2?0xffffu:UINT32_MAX,old=(*w>>shift)&field;
    if(s->mask==field)old=0;
    const uint32_t value=(old&~s->mask)|s->value;
    *w=(*w&~(field<<shift))|(value<<shift);
    printf("%08lx %u %08x\n",(unsigned long)s->address,s->width,value);
}
int main(void)
{
    for(unsigned i=0;i<a733_pcie_phy_sequence_count;++i)apply(&a733_pcie_phy_sequence[i]);
    for(unsigned i=0;i<a733_pcie_phy_finish_count;++i)apply(&a733_pcie_phy_finish[i]);
    return 0;
}
''')
run([compiler, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-I" + str(root / "include"),
     out / "table-trace.c", table_path, "-o", out / "table-trace"])
observed = run([out / "table-trace"])
(out / "reference-trace.txt").write_text(reference)
(out / "table-trace.txt").write_text(observed)
assert observed.splitlines() == reference.splitlines(), "primary-source PHY trace differs from the table"

# The three supported boundary selectors use the actual bootloader getter.
pmic = pmic_path.read_text()
decode = pmic[:pmic.index("#include")] + r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
#define CONFIG_SYS_SUNXI_R_I2C0_SLAVE 0x36
#define ARRAY_SIZE(x) (sizeof(x)/sizeof(*(x)))
#define ALIGN(x,a) (((x)+(a)-1)&~((a)-1))
#define axp_err(...) assert(0)
static unsigned selector;
static int pmic_bus_read(unsigned a,unsigned r,u8 *out){assert(a==0x36);
 if(r==0x20)*out=128;else {assert(r==0x2b);*out=selector;}return 0;}
'''
decode += pmic_header.read_text() + "\n"
decode += block(pmic, r"typedef struct _axp_contrl_info") + " axp_contrl_info;\n"
decode += "axp_contrl_info pmu_axp8191_ctrl_tbl[]={" + re.search(r'\{ "bldo2",[^}]+\}', pmic)[0] + "};\n"
decode += block(pmic, r"static axp_contrl_info \*get_ctrl_info_from_tbl\(") + "\n"
decode += block(pmic, r"static int pmu_axp8191_get_voltage\(") + "\n"
decode += 'int main(void){unsigned codes[]={0,13,29};for(unsigned i=0;i<3;++i){selector=codes[i];assert(pmu_axp8191_get_voltage("bldo2")==500+100*(int)selector);}return 0;}\n'
(out / "bldo2-reference.c").write_text(decode)
run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers", out / "bldo2-reference.c", "-o", out / "bldo2-reference"])
run([out / "bldo2-reference"])
artifacts = {str(p.relative_to(out)): hashlib.sha256(p.read_bytes()).hexdigest()
             for p in out.iterdir() if p.is_file() and p.name != "results.json"}
result = {"status": "PASS", "inputs": inputs, "artifacts": artifacts,
          "scope": "actual source PHY helper against the service's PHY table; actual BLDO2 getter",
          "limitations": ["registers are modeled", "no physical endpoint, bus deadline or electrical qualification"]}
(out / "results.json").write_text(json.dumps(result, indent=2) + "\n")
print("PASS PCIe PHY table against the vendor helper and the BLDO2 getter")
