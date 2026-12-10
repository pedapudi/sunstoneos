#!/usr/bin/env python3
"""Check Wi-Fi management wire bytes against pinned full-MAC headers and source."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [
    ['--reference-dir', '{cache}/sources/radio/kernel/drivers/net/wireless/aic8800/aic8800_fdrv',
     '--userconfig', '{cache}/sources/radio/firmware/aic8800d80/aic_userconfig_8800d80.txt', '--binding-vectors', '{cache}/evidence/radio-runtime-20261016/model/binding-vectors.bin', '--evidence', '{output}'],
]
REFERENCES = {
    "lmac_msg.h": "916df5d5a2346a6504b35bad2fc221233e959a4a68de3d1bd61b1df6dfaf12d3",
    "lmac_mac.h": "90dae163c4350a7786194c4b1f12f7e1d7012cdf1ffda683ff6f116d72bcddce",
    "lmac_types.h": "90a8d7471e1f738cfd951c2cc6e362f06261fe4ed848b554d0a8b5fdcb1a209f",
    "rwnx_msg_tx.c": "755c5c635cbf157f0f5363550ca1023c7f05eeca1b0cb2e0db53dcf9d38dbd91",
    "rwnx_msg_rx.c": "9eed44d33b2f6241171e47648ba67e5d193d0e54558fa9f878e8821afe8f9f2b",
    "rwnx_main.c": "c33c214992334186b4857090600c8f86a0bb92ca62b923c40f3cc51f48966cf8",
    "rwnx_mod_params.c": "ace43d03d693995c4272a1c5360f3ad17b985f004c2e7abefa33e48ef856dda6",
    "rwnx_platform.c": "39611e9107beaf67be408fe6c249ab60b7bf75583190d6bd851f9c41027d795e",
    "aicwf_8800d80.c": "b102320fe7ffd98f51c04bd419e9359f78fd181bd3e71e0aaa2d3a6bcf5b2cb5",
    "Makefile": "447e4982d090a6587ef1c321eb6450c8e683a71c204acec3e9df34fc57bbcd03",
}
SOURCES = ["checks/aic8800-wifi.c", "drivers/net/aic8800_wifi.c", "drivers/net/aic8800_security.c", "drivers/net/aic8800_data.c", "drivers/net/aic8800_runtime.c",
           "drivers/net/aic8800_firmware.c", "drivers/net/aic8800_sdio_transport.c",
           "drivers/net/aic8800_sdio_codec.c", "drivers/storage/storage_digest.c", "drivers/storage/sunxi_sdio.c", "drivers/storage/sdio_card.c"]
# Each mutant restores an exact-length rule the reference does not have; the check must refuse it. The board's
# firmware sends MM_KEY_ADD_CFM as two bytes (run 6, entry 1794745255109339882-f869332f).
MUTANTS = [
    ("drivers/net/aic8800_security.c", "s->operation==AIC8800_SECURITY_ADD&&r->parameter_bytes<2)goto fail;",
     "s->operation==AIC8800_SECURITY_ADD&&r->parameter_bytes!=4)goto fail;", "MM_KEY_ADD_CFM must be exactly 4 bytes"),
    ("drivers/net/aic8800_wifi.c", "if(r->parameter_bytes<852)goto malformed;",
     "if(r->parameter_bytes!=852)goto malformed;", "SM_CONNECT_IND must be exactly 852 bytes"),
]
# Each mutant leaves a record the worker takes (aic8800_wifi_takes) unconsumed, unheld and unstopped, which the dispatcher
# faults on as claimed but unpublished, as both records did while the dispatcher kept its own copy of the rule.
MUTANTS += [
    ("drivers/net/aic8800_wifi.c", "return got?AIC8800_CODEC_UNRELATED:AIC8800_CODEC_OK;",
     "return AIC8800_CODEC_UNRELATED;", "a skipped scan result is left unrelated"),
    ("drivers/net/aic8800_wifi.c", "if(p[8]){w->link=AIC8800_WIFI_LINK_UNRESOLVED;goto malformed;}",
     "if(p[8]){w->link=AIC8800_WIFI_LINK_UNRESOLVED;return AIC8800_CODEC_UNRELATED;}", "a roamed connection is left unrelated"),
]
HEADERS = ["include/aic8800_wifi.h", "include/aic8800_security.h", "include/aic8800_data.h", "include/aic8800_runtime.h", "include/aic8800_firmware.h",
           "include/aic8800_sdio_transport.h", "include/aic8800_sdio_codec.h", "include/sunxi_sdio.h",
           "include/sdio_card.h", "include/aic8800_fault_site.h", "checks/aic8800-runtime.c", "checks/aic8800-sdio-transport.c", "checks/sdio-controller.c"]


# The ME_CONFIG fields after `struct me_config_req me={0};` in a reference program, power save aside.
ME_CONFIG = r'''
    /* rwnx_send_me_config_req after rwnx_handle_dynparams for the D80 (rwnx_mod_params.c): default module parameters
     * (nss 1, LDPC, STBC, SGI, use_2040, amsdu_rx_max 2, bfmee, murx, mutx) plus the D80's use_80 and sgi80. The
     * IEEE 802.11 field values are named as in Linux include/linux/ieee80211*.h. */
    me.ht_cap.ht_capa_info=0x0001/*LDPC*/|0x0002/*SUP_WIDTH_20_40*/|0x0020/*SGI_20*/|0x0040/*SGI_40*/|
        1<<8/*RX_STBC 1*/|0x0800/*MAX_AMSDU*/;
    me.ht_cap.a_mpdu_param=3/*MAX_AMPDU_64K*/|7<<2/*MPDU_DENSITY_16*/;
    me.ht_cap.mcs_rate[0]=0xff;me.ht_cap.mcs_rate[4]=1/*MCS32*/;me.ht_cap.mcs_rate[10]=150/*rx_highest*/;
    me.ht_cap.mcs_rate[12]=1/*MCS_TX_DEFINED*/;
    me.vht_cap.vht_capa_info=7u<<23/*MAX_A_MPDU_LENGTH_EXPONENT*/|0x20/*SHORT_GI_80*/|0x100/*RXSTBC_1*/|0x10/*RXLDPC*/|
        0x1000/*SU_BEAMFORMEE*/|3u<<13/*BEAMFORMEE_STS*/|2/*amsdu_rx_max*/|0x00100000/*MU_BEAMFORMEE*/|0x00080000/*MU_BEAMFORMER*/;
    me.vht_cap.rx_mcs_map=me.vht_cap.tx_mcs_map=0xfffe/*MCS 0-9 on one stream*/;
    me.vht_cap.rx_highest=me.vht_cap.tx_highest=390/*mcs_map_to_rate[BW_80][0_9]*/;
    me.he_cap.mac_cap_info[2]=0x02/*ALL_ACK*/;
    const uint8_t phy[11]={0x02|0x04/*40 MHz in 2.4, 40/80 in 5*/,0x20|0x40|0x80/*LDPC, 0.8 us LTF+GI, midamble*/,
        0x01|0x02|0x20|0x08/*midamble, NDP 4x LTF, Doppler, STBC RX*/,0x18|0x40/*DCM 16-QAM, partial BW SU*/,
        0x01|0x0c/*SU beamformee, STS 4*/,0x40|0x80/*NG16*/,0x01|0x02|0x04|0x08|0x40|0x80/*codebook, triggered FB, PPE*/,
        0x04/*4x LTF 0.8 us GI*/,0x02/*20 MHz in 40 MHz HE PPDU*/,0x10|0x20/*full BW SU using MU*/,0};
    memcpy(me.he_cap.phy_cap_info,phy,11);
    me.he_cap.mcs_supp.rx_mcs_80=me.he_cap.mcs_supp.tx_mcs_80=0xfffe/*MCS 0-11 on one stream*/;
    me.he_cap.mcs_supp.rx_mcs_160=me.he_cap.mcs_supp.tx_mcs_160=0xffff;
    me.he_cap.mcs_supp.rx_mcs_80p80=me.he_cap.mcs_supp.tx_mcs_80p80=0xffff;
    const uint8_t ppe[4]={0x08|0x10|0x20,0x1c,0x07|0xc0,0x07};memcpy(me.he_cap.ppe_thres,ppe,4);
    me.tx_lft=1000/*RWNX_TX_LIFETIME_MS*/;me.phy_bw_max=PHY_CHNL_BW_80;me.ht_supp=me.vht_supp=me.he_supp=1;
    me.ant_div_on=(FEATURES&BIT(MM_FEAT_ANT_DIV_BIT))!=0;
'''


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


USERCONFIG = "995dbb9e4f2e7b19db838291f52be39af9ab673ad51b270c988216ccff1a720e"
# MM_VERSION_CFM features the C check's chip reports (checks/aic8800-wifi.c): only bit 8.
FEATURES = 1 << 8


def power_initializer(source, field="txpwr_lvl_v3"):
    start = source.index("{", source.index("." + field + " ="))
    depth = 0
    for i in range(start, len(source)):
        depth += (source[i] == "{") - (source[i] == "}")
        if depth == 0:
            return source[start:i+1]
    raise ValueError("Missing complete power profile")


def userconfig_power(platform, config):
    """Assignments that apply the vendor's user configuration as rwnx_plat_userconfig_parsing does for the D80: each
    line sets the first table entry whose key it starts with, followed by '=' (aicbsp_parse_key_val, with the empty
    D80 prefix); only the power-level tables are kept, and the 2.4 GHz table is then copied over the sent one."""
    table = []
    for m in re.finditer(r'MATCH_NODE\(nvram_info_t,\s*([\w.]+),\s*"(\w+)"\)|\{"(\w+)",\s*offsetof\(nvram_info_t,\s*([\w.]+)\)\s*\+\s*(\d+)\}',
                         platform[platform.index("parse_match_tab[]"):]):
        table.append((m.group(2), m.group(1), 0) if m.group(1) else (m.group(3), m.group(4), int(m.group(5))))
    out = []
    for line in config.splitlines():
        text = line.lstrip(" ")
        if text.startswith("#"):
            continue
        for key, field, index in table:
            rest = text[len(key):].lstrip(" ") if text.startswith(key) and len(text) > len(key) else ""
            if rest.startswith("="):
                value = int(rest[1:].split("#")[0].strip().strip('"'), 0) & 255
                if field.startswith("txpwr_lvl_v"):
                    out.append("((uint8_t *)&%s)[%d]=%d;" % (field.replace("txpwr_lvl_v", "lvl_v"), index, value))
                break
    return "\n    ".join(out)


def reference(a, out):
    shim = out / "shim/linux"; shim.mkdir(parents=True, exist_ok=True)
    (shim / "version.h").write_text("#define KERNEL_VERSION(a,b,c) (((a)<<16)|((b)<<8)|(c))\n#define LINUX_VERSION_CODE KERNEL_VERSION(6,1,0)\n")
    (shim / "types.h").write_text("#include <stdint.h>\n#include <stdbool.h>\ntypedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int8_t s8; typedef int16_t s16; typedef int32_t s32;\n#define __packed __attribute__((packed))\n")
    (shim / "bits.h").write_text("#define BIT(n) (1U<<(n))\n")
    (shim / "ieee80211.h").write_text("")
    platform = (a.reference_dir / "rwnx_platform.c").read_text()
    initial = power_initializer(platform); initial_v2 = power_initializer(platform, "txpwr_lvl_v2")
    assignments = userconfig_power(platform, a.userconfig.read_text())
    vectors = a.binding_vectors.read_bytes()
    assert len(vectors) == 256
    # The earlier binding source/Python comparison is reused; these bytes merely
    # supply one late-binding event to the new management serialization fixture.
    reply = ','.join(str(v) for v in vectors[16:32])
    source = r'''
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "lmac_msg.h"
static void emit(uint16_t id,const void *p,uint16_t size) {
    uint8_t h[4]={id,id>>8,size,size>>8};assert(fwrite(h,1,4,stdout)==4);
    if(size)assert(fwrite(p,1,size,stdout)==size);
}
#include <stddef.h>
/* aic8800_wifi.c writes SM_CONNECT's uapsd_queues (AC_VO, rwnx_mod_params.c) at byte 60 and the interface at 61. */
_Static_assert(offsetof(struct sm_connect_req,uapsd_queues)==60&&offsetof(struct sm_connect_req,vif_idx)==61,"connect");
int main(void) {
    /* rwnx_cfg80211_init for the D80: stack start with set_vendor_info CO_BIT(5), then the firmware version. */
    struct mm_set_stack_start_req stack={.is_stack_start=1,.set_vendor_info=1<<5};
    emit(MM_SET_STACK_START_REQ,&stack,sizeof(stack));
    uint8_t fw=0;emit(MM_GET_FW_VERSION_REQ,&fw,sizeof(fw));
    struct { txpwr_lvl_conf_v2_t txpwr_lvl_v2; txpwr_lvl_conf_v3_t txpwr_lvl_v3; } lvl={
        .txpwr_lvl_v2=(txpwr_lvl_conf_v2_t)POWER_V2_INITIALIZER,.txpwr_lvl_v3=(txpwr_lvl_conf_v3_t)POWER_INITIALIZER};
    #define lvl_v2 lvl.txpwr_lvl_v2
    #define lvl_v3 lvl.txpwr_lvl_v3
    USERCONFIG_ASSIGNMENTS
    memcpy(&lvl.txpwr_lvl_v3,&lvl.txpwr_lvl_v2,sizeof(lvl.txpwr_lvl_v2));
    struct mm_set_txpwr_lvl_req power={0};power.txpwr_lvl_v3=lvl.txpwr_lvl_v3;
    emit(MM_SET_TXPWR_IDX_LVL_REQ,&power,sizeof(power));
    struct mm_set_rf_calib_req cal={.cal_cfg_24g=0x0f8f,.cal_cfg_5g=0x0f0f,
        .param_alpha=0x0c34c008,.bt_calib_param=0x264203};emit(MM_SET_RF_CALIB_REQ,&cal,sizeof(cal));
    struct mm_get_mac_addr_req mac={.get=1};emit(MM_GET_MAC_ADDR_REQ,&mac,sizeof(mac));
    emit(MM_RESET_REQ,NULL,0);emit(MM_VERSION_REQ,NULL,0);
    uint8_t binding[16]={BINDING_REPLY};emit(0x0415,binding,16);
    struct me_config_req me={0};ME_CAPABILITIES
    emit(ME_CONFIG_REQ,&me,sizeof(me));
    struct me_chan_config_req channels={0};channels.chan2G4_cnt=1;channels.chan5G_cnt=1;
    channels.chan2G4[0]=(struct mac_chan_def){.freq=2412,.band=0,.flags=CHAN_NO_IR,.tx_power=17};
    channels.chan5G[0]=(struct mac_chan_def){.freq=5180,.band=1,.flags=CHAN_NO_IR|CHAN_RADAR,.tx_power=10};
    emit(ME_CHAN_CONFIG_REQ,&channels,sizeof(channels));
    /* aic_ipc_setting: CHANNEL_ACCESS_REQ, before the interface exists. */
    struct mm_set_channel_access_req access={.hwconfig_id=CHANNEL_ACCESS_REQ,.edca={0,0x138542,0,0},.vif_idx=0,
        .retry_cnt=0x1e,.rc_retry_cnt={2,2,7},.remove_1m2m=1};
    emit(MM_SET_VENDOR_HWCONFIG_REQ,&access,sizeof(access));
    struct mm_start_req start={.uapsd_timeout=(FEATURES&BIT(MM_FEAT_UAPSD_BIT))?300:0,.lp_clk_accuracy=20};
    emit(MM_START_REQ,&start,sizeof(start));
    struct mm_set_coex_req coex={.bt_on=1,.enable_nullcts=1};emit(MM_SET_COEX_REQ,&coex,sizeof(coex));
    struct mm_add_if_req add={.type=MM_STA};uint8_t addr[6]={2,1,2,3,4,5};memcpy(&add.addr,addr,6);
    emit(MM_ADD_IF_REQ,&add,sizeof(add));
    struct scanu_start_req scan={0};scan.chan[0]=channels.chan2G4[0];scan.chan[1]=channels.chan5G[0];
    memset(&scan.bssid,255,sizeof(scan.bssid));scan.vif_idx=1;scan.chan_cnt=2;
    emit(SCANU_START_REQ,&scan,sizeof(scan));return 0;
}
'''.replace("ME_CAPABILITIES", ME_CONFIG).replace("POWER_V2_INITIALIZER", initial_v2).replace("POWER_INITIALIZER", initial)
    source = source.replace("BINDING_REPLY", reply).replace("USERCONFIG_ASSIGNMENTS", assignments)
    source = source.replace("#include \"lmac_msg.h\"", "#include \"lmac_msg.h\"\n#define FEATURES %#x" % FEATURES)
    wrapper = out / "reference.c"; wrapper.write_text(source)
    executable = out / "reference"
    cmd = [a.cc, "-std=c11", "-O2", "-DCONFIG_RWNX_FULLMAC", "-DAICWF_SDIO_SUPPORT", "-I", str(out / "shim"),
           "-I", str(a.reference_dir), str(wrapper), "-o", str(executable)]
    subprocess.run(cmd, check=True, capture_output=True)
    data = subprocess.check_output([str(executable)]); (out / "parameters.bin").write_bytes(data)
    at = 0; packets = []
    while at < len(data):
        ident, size = struct.unpack_from("<HH", data, at); at += 4
        params = data[at:at+size]; assert len(params) == size; at += size
        payload = bytes(4) + struct.pack("<4H", ident, ident >> 10, 100, size) + params
        header = struct.pack("<HB", len(payload), 0x11); crc = 0
        for byte in header:
            crc ^= byte
            for _ in range(8):
                crc = ((crc << 1) ^ (7 if crc & 128 else 0)) & 255
        packet = header + bytes([crc]) + payload
        assert len(packet) + 4 <= 512
        packets.append(packet.ljust(512, b"\0"))
    assert len(packets) == 15
    transcript = out / "transcript.bin"; transcript.write_bytes(b"".join(packets))
    return {"command": cmd, "wrapper_sha256": digest(wrapper), "executable_sha256": digest(executable),
            "parameter_sha256": digest(out / "parameters.bin"), "transcript_sha256": digest(transcript)}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--reference-dir", type=Path, required=True)
    p.add_argument("--userconfig", type=Path, required=True)
    p.add_argument("--binding-vectors", type=Path, required=True)
    p.add_argument("--evidence", type=Path, required=True)
    p.add_argument("--cc", default="cc")
    a = p.parse_args(); out = a.evidence.resolve(); out.mkdir(parents=True, exist_ok=True)
    for name, wanted in REFERENCES.items():
        assert digest(a.reference_dir / name) == wanted, name
    assert digest(a.userconfig) == USERCONFIG, a.userconfig
    ref = reference(a, out)
    executable = out / "aic8800-wifi-check"
    cmd = [a.cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
           "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(ROOT / "include")]
    cmd += [str(ROOT / name) for name in SOURCES] + ["-o", str(executable)]
    build = subprocess.run(cmd, capture_output=True, text=True)
    record = {"command": cmd, "build_exit_code": build.returncode, "build_stderr": build.stderr,
              "reference": ref, "references": REFERENCES, "binding_vectors_sha256": digest(a.binding_vectors),
              "binding_vectors_path": str(a.binding_vectors), "runner_sha256": digest(Path(__file__)),
              "sources": {n: digest(ROOT / n) for n in SOURCES + HEADERS},
              "compiler": subprocess.check_output([a.cc, "--version"], text=True).splitlines()[0]}
    if not build.returncode:
        run_cmd = [str(executable), str(out / "transcript.bin"), str(a.binding_vectors)]
        run = subprocess.run(run_cmd, capture_output=True, text=True)
        record.update(run_command=run_cmd, exit_code=run.returncode, stdout=run.stdout,
                      stderr=run.stderr, executable_sha256=digest(executable))
    refused = []
    if not build.returncode and record.get("exit_code") == 0:
        for index, (source, old, new, why) in enumerate(MUTANTS):
            text = (ROOT / source).read_text()
            assert text.count(old) == 1, (source, old)
            directory = out / ("mutant-%d" % index); directory.mkdir(exist_ok=True)
            mutated = directory / Path(source).name; mutated.write_text(text.replace(old, new, 1))
            mutant_exe = directory / "aic8800-wifi-check"
            mutant_cmd = [str(mutated) if part == str(ROOT / source) else part for part in cmd[:-1]] + [str(mutant_exe)]
            subprocess.run(mutant_cmd, check=True, capture_output=True, text=True)
            mutant_run = subprocess.run([str(mutant_exe)] + run_cmd[1:], capture_output=True, text=True)
            refused.append({"mutant": why, "exit_code": mutant_run.returncode, "refused": mutant_run.returncode != 0})
        record["mutants"] = refused
    passed = not build.returncode and record.get("exit_code") == 0 and refused and all(m["refused"] for m in refused)
    record["result"] = "passed" if passed else "failed"
    (out / "results.json").write_text(json.dumps(record, indent=2) + "\n")
    print(json.dumps({"result": record["result"], "stdout": record.get("stdout", ""),
                      "stderr": record.get("stderr", build.stderr), "evidence": str(out)}))
    raise SystemExit(0 if record["result"] == "passed" else 1)


if __name__ == "__main__":
    main()
