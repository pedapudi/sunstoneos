#!/usr/bin/env python3
"""Authenticate the pinned network stack; build/run only the composed network model."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import shutil
import tarfile
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness
ROOT=Path(__file__).resolve().parents[1]
GATE_RUNS = [
    ['--case', 'generation', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'offline', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'entropy', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'late', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'window', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'upload', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'upload-request', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'credit-stall', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'alias', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'inbound', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'inbound-cancel', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'inbound-timeout', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'inbound-queue', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'inbound-late-child', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'inbound-lost-child', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'inbound-pending', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
    ['--case', 'rekey', '--tcp', '{cache}/sources/radio/stacks/FreeRTOS-Plus-TCP-b86ad086e9870099bb0ac18a75dcb7f6dd508cc7', '--rsn', '{cache}/sources/radio/stacks/wpa_supplicant-2.12', '--kernel', '{cache}/sources/FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2', '--tinyusb', '{cache}/sources/tinyusb-d668b0abb7219b9ce324fa88d46604bb9e869973', '--headers', '{cache}/host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/aarch64-none-elf/include', '--linker', '{cache}/host/usr/lib/llvm-21/bin/ld.lld', '--qemu', '{cache}/host/usr/bin/qemu-system-aarch64', '--evidence', '{output}'],
]
TCP_REV="b86ad086e9870099bb0ac18a75dcb7f6dd508cc7"
TCP_ARCHIVE_SHA="60a2eea0de133948bb9a12f09abcba8e47800c3bbf61fe42fc7db6af453f142a"
def digest(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def verify(path):
    archive=path.parent/"FreeRTOS-Plus-TCP-b86ad086.tar.gz"
    assert digest(archive)==TCP_ARCHIVE_SHA
    manifest={}
    with tarfile.open(archive) as tar:
        for member in tar.getmembers():
            relative=Path(member.name).relative_to("FreeRTOS-Plus-TCP-"+TCP_REV)
            if member.isfile() and (relative.parts[0]=="source" or str(relative) in ["LICENSE.md","History.txt"]):
                data=tar.extractfile(member).read();assert (path/relative).read_bytes()==data,str(relative)
                manifest[str(relative)]=hashlib.sha256(data).hexdigest()
    return manifest

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument("--verify-source",type=Path)
    p.add_argument("--tinyusb",type=Path);p.add_argument("--tcp",type=Path);p.add_argument("--rsn",type=Path);p.add_argument("--kernel",type=Path)
    p.add_argument("--headers",type=Path);p.add_argument("--linker",type=Path);p.add_argument("--qemu",type=Path)
    p.add_argument("--case",choices=["generation","offline","entropy","late","window","upload","upload-request","upload-buffers","credit-stall","alias","inbound","inbound-cancel","inbound-timeout","inbound-queue","inbound-late-child","inbound-lost-child","inbound-pending","rekey","sae"],default="generation")
    p.add_argument("--openssl",type=Path,help="pinned OpenSSL tree; build the model with OpenSSL crypto and SAE");p.add_argument("--evidence",type=Path);p.add_argument("--build-only",action="store_true")
    a=p.parse_args()
    if a.verify_source:verify(a.verify_source.resolve());print("Pinned FreeRTOS+TCP source matches");return
    assert all([a.tcp,a.rsn,a.kernel,a.headers,a.linker,a.evidence,a.tinyusb])
    out=a.evidence.resolve();out.mkdir(parents=True,exist_ok=True)
    source=out/"project";source.mkdir(exist_ok=True)
    (source/"CMakeLists.txt").write_text(f'cmake_minimum_required(VERSION 3.24)\nproject(network_composition C ASM)\nadd_subdirectory("{ROOT}" base)\nif(NOT TARGET radio-network-model)\ninclude("{ROOT}/cmake/radio-network.cmake")\nendif()\n')
    toolchain=out/"toolchain.cmake"
    toolchain.write_text(f'set(CMAKE_SYSTEM_NAME Generic)\nset(CMAKE_SYSTEM_PROCESSOR aarch64)\nset(CMAKE_C_COMPILER clang)\nset(CMAKE_ASM_COMPILER clang)\nset(CMAKE_C_COMPILER_TARGET aarch64-none-elf)\nset(CMAKE_ASM_COMPILER_TARGET aarch64-none-elf)\nset(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)\nset(CMAKE_EXE_LINKER_FLAGS_INIT "--ld-path={a.linker}")\nset(SUNSTONE_LLD "{a.linker}")\n# The repository toolchain also defines the path-map helpers its CMakeLists uses.\ninclude("{ROOT}/cmake/aarch64-clang.cmake")\n')
    result={"tcp_archive_sha256":TCP_ARCHIVE_SHA,"tcp_source":verify(a.tcp.resolve()),"commands":[]}
    commands=[["cmake","-S",str(source),"-B",str(out/"build"),f"-DCMAKE_TOOLCHAIN_FILE={toolchain}",f"-DFREERTOS_DIR={a.kernel}",f"-DSUNSTONE_TCP_DIR={a.tcp}",f"-DSUNSTONE_RSN_DIR={a.rsn}",f"-DSUNSTONE_NETWORK_C_HEADERS={a.headers}",f"-DSUNSTONE_LLD={a.linker}",f"-DTINYUSB_DIR={a.tinyusb}","-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"]+
              ([f"-DSUNSTONE_OPENSSL_DIR={a.openssl}","-DSUNSTONE_RADIO_SAE=ON"] if a.openssl else ["-DSUNSTONE_RADIO_SAE=OFF"]),
              ["cmake","--build",str(out/"build"),"--target","radio-network-model","-j4"]]
    for cmd in commands:
        run=subprocess.run(cmd,capture_output=True,text=True);result["commands"].append({"command":cmd,"exit_code":run.returncode,"stdout":run.stdout,"stderr":run.stderr})
        if run.returncode:break
    if not run.returncode:
        matches=list((out/"build").rglob("radio-network-model.elf"));assert len(matches)==1,matches
        elf=matches[0];result["elf_sha256"]=digest(elf)
        artifact=out/("radio-network-"+result["elf_sha256"]+".elf");shutil.copyfile(elf,artifact);result["artifact"]=str(artifact)
        if not a.build_only:
            assert a.qemu
            cmd=[str(a.qemu),"-M","virt,gic-version=3,secure=off,virtualization=off",*harness.QEMU_DETERMINISTIC,"-cpu","cortex-a53","-m","128M","-nographic","-nic","none","-monitor","none","-semihosting-config","enable=on,target=native,arg="+a.case,"-kernel",str(elf)]
            run=harness.run_qemu(cmd,harness.qemu_kill_seconds("radio-network"))
            result["run"]={"command":cmd,"exit_code":run.returncode,"stdout":run.stdout,"stderr":run.stderr}
    names=["checks/radio-network.c","checks/radio-network.py","cmake/radio-network.cmake",
           "drivers/net/aic8800_network.c","drivers/net/sunstone_net.c","include/aic8800_network.h",
           "include/sunstone_net.h","network/allocator.c","network/include/FreeRTOSConfig.h",
           "network/include/FreeRTOSIPConfig.h","docs/radio-network.md",
           "patches/freertos-tcp-arp-hold.patch","patches/freertos-tcp-udp-arp-hold.patch",
           "patches/freertos-tcp-send.patch"]
    names += ["checks/aic8800-runtime.c","checks/aic8800-sdio-transport.c","checks/sdio-controller.c"]
    if a.openssl:names += ["checks/sae-openssl-native.c","cmake/openssl.cmake","drivers/net/aic8800_sae.c",
        "drivers/net/aic8800_openssl.c","drivers/net/aic8800_openssl_libc.c","include/aic8800_openssl.h"]
    result["source_sha256"]={n:digest(ROOT/n) for n in names if (ROOT/n).is_file()}
    result.update(result="passed" if not run.returncode else "failed",exit_code=run.returncode)
    (out/"results.json").write_text(json.dumps(result,indent=2)+"\n")
    print(result["result"],run.stdout[-1500:],run.stderr[-5000:]);raise SystemExit(run.returncode!=0)
if __name__=="__main__":main()
