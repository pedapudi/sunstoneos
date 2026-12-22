#!/usr/bin/env python3
"""Check native storage waits against an asynchronously published return deadline."""
import argparse
import importlib.util
from pathlib import Path
import subprocess
import sys
sys.dont_write_bytecode=True
ROOT=Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('owner_check',ROOT/'checks/os-quiesce-storage.py')
owner_check=importlib.util.module_from_spec(spec);spec.loader.exec_module(owner_check)
CHECK_INPUTS=['drivers/storage/fat32_rw.c','include/fat32_rw.h','apps/os/sd_owner.c','apps/os/large_sd.c','apps/os/cpu-return.h','apps/os/sd_hw.h','drivers/storage/storage_wait.c',
              'apps/os/os-boot.h','platform/a733-smp-cached/boot.h',
              'drivers/storage/sunxi_mmc.c','include/storage_wait.h','include/sunxi_mmc.h',
              'checks/os-quiesce-storage-wait.c','checks/os-quiesce-storage-lock.c',
              'drivers/storage/a733_mmc_platform_native.c','platform/a733/shared_locks.c','checks/platform-lock-step.py']

def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=True)
    source=(ROOT/'apps/os/large_sd.c').read_text()
    helpers='\n'.join(owner_check.function(source,n) for n in ['dma_sync','media_retired','sd_closing','sd_deadline','sd_attempt_deadline','read_attempt_us','sd_time_left','sd_admission','sd_sleep','sd_pause','recover_fail','recover_blocking'])
    helpers+='\n'+owner_check.function((ROOT/'drivers/storage/sunxi_mmc.c').read_text(),'sunxi_mmc_au_sectors')
    drive=source.index('struct drive {')
    helpers+='\n'+source[drive:source.index('};',drive)+2]+'\n'
    helpers+='static volatile enum sunxi_mmc_wait last_hint;\nstatic _Atomic uint64_t recheck_count,sleep_us,sleep_count;\n'
    helpers+='\n'.join(owner_check.function(source,n) for n in ['dr_poll','recheck_for','dr_hint','dr_now','dr_sleep','dr_live','drive_operations','drive_platform','read_blocking','hw_write_piece','hw_allocation_unit','retain_platform'])
    helpers+='\n'+owner_check.function(source,'sd_read')
    helpers+='\n'+owner_check.function((ROOT/'apps/os/sd_owner.c').read_text(),'writer_read')
    helpers+='\n'+owner_check.function((ROOT/'apps/os/sd_owner.c').read_text(),'ss_card_open_read_only')
    start=source.index('/* Restore the clock, the pins and the rail when the last region has loaded. */')
    start=source.index('void os_sd_close_owner_device(void)\n{',start)+len('void os_sd_close_owner_device(void)\n');depth,end=1,start+1
    while depth:depth+=(source[end]=='{')-(source[end]=='}');end+=1
    helpers+='\nstatic void close_owner(void)\n'+source[start:end]
    a=source.index('/* Identification waits for what ends each step')
    a=source.index('        for (uint64_t wake',a); b=source.index('        if (start18 || !found_at_1v8())',a)
    helpers+='\nstatic const void *identify_owner(void) {\n'+source[a:b]+'return (const void *)1;}\n'
    a=source.index('        enum a733_mmc_platform_result c;',b)
    b=source.index('        memset(&platform, 0, sizeof platform);',a)
    helpers+='\nstatic const void *reentry_close(void) {\n'+source[a:b]+'return (const void *)1;}\n'
    pauses=source.index('#define PMIC_PAUSES ');helpers+='\n'+source[pauses:source.index('\n',pauses)]+'\n'
    a=source.index('    for (unsigned waited = 0;');b=source.index('    struct device_memory_extent extent;',a)
    helpers+='\nstatic const void *pmic_wait(void) {\n'+source[a:b]+'return (const void *)1;}\n'
    opening=owner_check.function(source,'os_sd_open_owner')
    assert opening.index('sunstone_deadline_register()')<opening.index('os_sd_open_owner_device()')
    common=['clang-21','-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-function',
            '-fsanitize=address,undefined','-fno-sanitize-recover=all','-I'+str(ROOT/'include')]
    fat=args.output/'fat32_rw.o'
    subprocess.run(common+['-c',str(ROOT/'drivers/storage/fat32_rw.c'),'-o',str(fat)],check=True)
    def run(name,text):
        out=args.output/name;out.mkdir(exist_ok=True);(out/'storage-native-wait-model.h').write_text(text)
        command=common+['-I'+str(out),'-I'+str(ROOT/'apps/os'),'-I'+str(ROOT/'platform/a733-smp-cached'),
                        str(ROOT/'checks/os-quiesce-storage-wait.c'),str(ROOT/'drivers/storage/storage_wait.c'),
                        str(fat),'-o',str(out/'check')]
        if name=='wide':
            command.insert(1,'-DOS_SD_READ_SECTORS=8192')
        build=subprocess.run(command,capture_output=True,text=True);(out/'build.log').write_text(build.stdout+build.stderr)
        assert build.returncode==0,build.stderr
        log=''
        for case in (range(18,23) if name=='wide' else range(22 if name=='current' else 18)):
            result=subprocess.run([str(out/'check'),str(case)],capture_output=True,text=True)
            log+=result.stdout+result.stderr
            if result.returncode:break
        (out/'result.log').write_text(log)
        return result.returncode==0,log
    passed,log=run('current',helpers);assert passed,log;print(log.strip())
    passed,log=run('wide',helpers);assert passed,log;print(log.strip())
    mutations={
        'no-shared-deadline':helpers.replace('if(closing&&closing<deadline)deadline=closing;','(void)closing;'),
        'retry-after-return':helpers.replace('if(sd_closing())return 0;',''),
        'poll-after-expiry':helpers.replace('if(!sd_time_left(OS_NO_DEADLINE_US)){d->r=A733_MMC_ERROR;return 1;}',''),
        'unknown-deadline':helpers.replace('if(sd_closing()&&!os_stop_deadline_us())return 0;',''),
        # The close polls past its deadline, or frees the buffers before the controller proved them closed.
        'close-poll-after-deadline':helpers.replace('if(!sd_time_left(deadline)){r=A733_MMC_ERROR;break;}',''),
        'close-clears-unproven-buffer':helpers.replace('if (r != A733_MMC_CLOSED) {','if (r != A733_MMC_CLOSED) {buffers=NULL;'),
        # Identification sleeps a millisecond while a command is on the bus, or polls through the core's timed hold.
        'identify-tick-per-command':helpers.replace('else { taskYIELD(); continue; }','else sd_pause();'),
        'identify-spins-through-hold':helpers.replace('== SUNXI_MMC_WAIT_TIMER) sd_sleep(us);','== SUNXI_MMC_WAIT_TIMER) taskYIELD();'),
    }
    for name,text in mutations.items():assert not run(name,text)[0],name
    print('PASS native storage wait and read cases at default and 4 MiB limits and %d deadline/admission/close/identification mutants; hardware is modeled' % len(mutations))
    spec=importlib.util.spec_from_file_location('lock_check',ROOT/'checks/platform-lock-step.py')
    lock_check=importlib.util.module_from_spec(spec);spec.loader.exec_module(lock_check)
    locks=(ROOT/'platform/a733/shared_locks.c').read_text()
    locks=locks[locks.index('static uint64_t lock_deadline('):]
    native=(ROOT/'drivers/storage/a733_mmc_platform_native.c').read_text()
    fixture=(ROOT/'checks/os-quiesce-storage-lock.c').read_text()
    def native_run(name,lock_source,native_source):
        out=args.output/name;out.mkdir(exist_ok=True)
        (out/'storage-native-current.c').write_text(native_source)
        (out/'check.c').write_text(lock_check.SHIM+lock_source+fixture)
        command=['clang-21','-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-function',
                 '-fsanitize=address,undefined','-fno-sanitize-recover=all','-I'+str(out),'-I'+str(ROOT/'include'),
                 str(out/'check.c'),str(ROOT/'drivers/storage/a733_storage_bounds.c'),str(ROOT/'drivers/storage/storage_digest.c'),'-o',str(out/'check')]
        if name=='wide':
            command.insert(1,'-DOS_SD_READ_SECTORS=8192')
        build=subprocess.run(command,capture_output=True,text=True);(out/'build.log').write_text(build.stdout+build.stderr)
        assert build.returncode==0,build.stderr
        result=subprocess.run([str(out/'check')],capture_output=True,text=True);(out/'result.log').write_text(result.stdout+result.stderr)
        return result
    result=native_run('native-lock',locks,native);assert not result.returncode,result.stdout+result.stderr;print(result.stdout.strip())
    variants=[(locks.replace('deadline=lock_deadline(p,deadline);',''),native),
              (locks,native.replace('!a733_platform_lock_live(n->locks)','0')),
              (locks,native.replace('a733_platform_lock_live(n->locks)&&',''))]
    for index,(l,n) in enumerate(variants):assert native_run('native-lock-mutant-'+str(index),l,n).returncode!=0
    print('PASS three native MMC held-lock/time/MMIO mutations')
if __name__=='__main__':main()
