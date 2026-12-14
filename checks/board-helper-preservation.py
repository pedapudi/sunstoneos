#!/usr/bin/env python3
"""Check the runner's rail helper DRAM save and restore and its refusals before device access, without USB or an ELF build.

The pinned rail helper runs from FEL before the launch and again after the run (restore-rails); it saves and restores the
DRAM it overwrites when the run preserves DRAM. An OS bench run preserves none (tools/board_images.py policy); the bench
run itself is modeled in checks/board-runner.py."""
import argparse
import contextlib
import hashlib
import io
from pathlib import Path
import struct
import sys
import types
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
# S_WDG's mode register (tools/board.py S_WDG_MODE): the runner arms S_WDG beside WDT0 around the rail helper and
# disarms it after the return. The modeled board reads it back armed, then disarmed.
S_WDG_MODE = '0x7021014'


def s_wdg_reply(values):
    """The modeled board's reply to the runner's S_WDG arming, readback and disarm; None for any other request."""
    if values[1:2] != (S_WDG_MODE,):
        return None
    if values[0] == 'readl':
        return '0xb1 0x1 0x2'
    return '0x0' if values[-2:] == ('readl', S_WDG_MODE) else ''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--tool-tree', type=Path, default=ROOT)
    parser.add_argument('--rail-elf', type=Path)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    sys.path.insert(0, str(args.tool_tree/'tools'))
    import board
    import board_images as images
    # The board runner's FEL lock, run evidence and scratch go to this check's own directory (checks/gate-slots.py).
    board.CACHE = args.out.resolve()/'board-cache'; board.CACHE.mkdir()
    source = args.out/'model.bin'; source.write_bytes(b'MODEL ONLY')

    def make_plan():
        geo = {'output_address':0x41200000, 'output_bytes':104, 'cached_writable':[0x41200000,0x41201000],
               'application_regions':[{'address':0x45000000,'bytes':4096}]}
        plan = {'format':'generic', 'geometry':geo, 'image_ram':(0x41000000,0x50000),
                'input_regions':[{'address':0x46000000,'bytes':4096}], 'uploads':[(0x41000000,source)]}
        plan['preserve_regions'] = images.preservation_regions(plan)
        return plan

    real_load = images.load
    def selected_load(name, path):
        # The model image is no ELF: the application's name and the run description come from a stand-in.
        if name == 'runner_application_records':
            return types.SimpleNamespace(image_info=lambda image: {'application':'model'}, run_description=lambda values: None)
        return real_load(name, path)

    # Exercise the production pinned helper method, including its own uploads.
    if args.rail_elf:
        assert images.sha(args.rail_elf)=='ef63663020cf827f89811ef9cb60733a4965f70e518fe96ccd8821c59babfb5f'
        linked=images.symbols(args.rail_elf)
        assert linked['__heap_end'][0]==sum(board.RAIL_HELPER_DRAM)
        assert linked['__bss_end'][0]<=linked['__exception_stack_top'][0]<=linked['__monitor_stack_top'][0]<=sum(board.RAIL_HELPER_DRAM)
        assert images.sha(board.state.RAIL_HELPER)==board.state.RAIL_HELPER_SHA256
        print('PASS pinned helper ELF bounds include BSS, stacks and heap')
    for variant in ('normal','uncertain','corrupt','report-failed'):
        evidence=args.out/('helper-'+variant);evidence.mkdir()
        helper=evidence/'model-helper.bin';helper.write_bytes(b'MODEL HELPER')
        class RailOwner:
            def __init__(self):
                self.evidence=evidence;self.args=types.SimpleNamespace(rail_helper=helper)
                self.record={};self.events=[];self.clock=0
                self.memory={0x41000000:bytes([71])*board.RAIL_HELPER_DRAM[1],0x42000000:bytes([72])*16384}
                self.before=self.memory.copy()
            def journal(self):pass
            def elapsed_now(self):return self.clock
            def wall_now(self):return self.clock
            def instance_created(self,node):return self.clock      # the kernel dates the new instance when the model's wait returns
            node=None
            def read(self,address,size,path):
                data=self.memory[address];assert len(data)==size;path.write_bytes(data);return data
            def upload(self,address,path,*,expected_sha256=None):
                self.events.append(address)
                data=Path(path).read_bytes()
                assert expected_sha256 is None or hashlib.sha256(data).hexdigest()==expected_sha256
                self.memory[address]=data+self.memory[address][len(data):]
            def arm(self,*values,**kwargs):pass
            # The runner's own S_WDG arming and disarm, against the model's replies (s_wdg_reply).
            arm_s_wdg=board.Live.arm_s_wdg;disarm_s_wdg=board.Live.disarm_s_wdg;s_wdg_armed=False;failed=False
            def wait(self,*values):self.clock=1
            def returned(self):return (0 if variant=='uncertain' else 0xb1),0,{}
            def tx(self,*values):
                if (reply:=s_wdg_reply(values)) is not None:return reply
                if values==('readl','0x07090160'):return '0x10008002'
                assert values==('reset64','0x41000000')
                self.memory[0x41000000]=bytes([109])*len(self.memory[0x41000000])
                raw=bytearray(16384);struct.pack_into('<4Q',raw,0,0x534b4552,5,0,0)
                self.memory[0x42000000]=bytes(raw)
                if variant=='corrupt':
                    Path(self.record['rail_dram_backups']['rails'][-1]['file']).write_bytes(b'changed')
        owner=RailOwner()
        with patch.object(board.state,'RAIL_HELPER_SHA256',images.sha(helper)),\
             patch.object(images,'rail_result',side_effect=ValueError('invalid helper receipt') if variant=='report-failed' else None,
                          return_value={'dcdc3_uv':800000,'dcdc5_uv':800000}):
            try:board.Live.rails(owner)
            except ValueError:
                assert variant!='normal'
            else:assert variant=='normal'
        assert bool(owner.record.get('dram_restored'))==(variant=='normal')
        assert len(owner.events)==(4 if variant=='normal' else 2)
        if variant=='normal':assert owner.memory==owner.before
        print('PASS helper DRAM '+variant)
    # The restore after a return runs the same pinned both-rail helper and parser as the rails stage; its continuation
    # gate is independent of CLI input paths. DCDC3 left at 1050 mV by an expired raise is restored, not refused.
    for variant in ('normal','dcdc3-raised','refused','unretired','unrestored','development'):
        evidence=args.out/('post-helper-'+variant);evidence.mkdir()
        helper=evidence/'post-model.bin';helper.write_bytes(b'MODEL PINNED HELPER')
        lines=[f'{name} {phase} pll={pll:#x} mux={mux:#x} mhz={mhz} pat0=0 pat1=0 lfm=0'
               for name,pll,mux,mhz in board.state.BOOT_ROWS for phase in ('before','after')]
        lines += [f'SUPPLY dcdc5_uv=1000000 dcdc3_uv={1050000 if variant=="dcdc3-raised" else 800000} bin=4 dcxo_hz=26000000',
                  *(['VOLT dcdc3_selector=30 dcdc3_uv=800000'] if variant=='dcdc3-raised' else []),
                  'VOLT dcdc5_selector=30 dcdc5_uv=800000',
                  'REFUSED board bundle 33: CPU supplies' if variant=='refused' else board.state.RAIL_COMPLETE]
        payload=('\n'.join(lines)+'\n').encode()
        class PostOwner(RailOwner):
            def __init__(self):
                super().__init__()
                self.record={'normal_return':True,'native_retirement_validated':variant!='unretired',
                             'dram_restored':variant not in ('unrestored','development')}
                if variant=='development':
                    # A development run saved nothing, so the helper saves and restores nothing either.
                    self.record['dram_unsaved']=True
                    self.args=types.SimpleNamespace(rail_helper=helper,preserve_dram=False)
                self.args.rail_helper=helper
                self.memory[0x41000000]=bytes([71])*board.RAIL_HELPER_DRAM[1]
                self.before=self.memory.copy()
            def tx(self,*values):
                if (reply:=s_wdg_reply(values)) is not None:return reply
                if values==('readl','0x07090160'):return '0x10008002'
                assert values==('reset64','0x41000000')
                self.memory[0x41000000]=bytes([109])*len(self.memory[0x41000000])
                raw=bytearray(16384);struct.pack_into('<4Q',raw,0,0x534b4552,5,0,len(payload))
                raw[256:256+len(payload)]=payload;self.memory[0x42000000]=bytes(raw)
            def returned(self):return 0xb1,0,{}
        owner=PostOwner()
        with patch.object(board.state,'RAIL_HELPER_SHA256',images.sha(helper)):
            try:board.Live.rails(owner,'restore-rails')
            except ValueError:assert variant not in ('normal','dcdc3-raised','development')
            else:assert variant in ('normal','dcdc3-raised','development')
        # A refusal after the helper ran still restores the DRAM the helper overwrote, then raises the refusal.
        assert len(owner.events)==(4 if variant in ('normal','dcdc3-raised','refused') else 2 if variant=='development' else 0)
        if variant=='dcdc3-raised':assert owner.record['rails']['written']==['dcdc3','dcdc5']
        if variant=='refused':assert owner.memory==owner.before and owner.record['dram_restored']
        if variant in ('normal','dcdc3-raised'):assert owner.memory==owner.before
        if variant=='development':
            assert 'rail_dram_backups' not in owner.record and not owner.record['dram_restored']
            assert owner.record['rail_runs']['restore-rails'].get('dram_restored') is None
        print('PASS post helper '+variant)
    evidence=args.out/'missing-post-helper'
    parser=argparse.ArgumentParser();board.run_options(parser)
    options=parser.parse_args([str(source),'--port','3-1','--restore-rails']);options.evidence=evidence
    with patch.object(images,'inspect',return_value={'entry_guard':True,'descriptor':{}}),\
         patch.object(images,'policy'),patch.object(options,'rail_helper',args.out/'absent-helper'),\
         contextlib.redirect_stdout(io.StringIO()):
        result=board.run_image(options,lambda *v: (_ for _ in ()).throw(AssertionError('opened board before helper admission')))
    assert result['outcome']=='refused-before-launch' and 'Approved rail helper is absent' in result['first_failure']['detail']
    print('PASS missing rail helper refuses before device access')
    for label,binding in [('wrong-image',{'image_sha256':'0'*64}),('not-dict',[]),('missing-hash',{})]:
        decoder=args.out/(label+'-decoder.py')
        decoder.write_text('BINDING = '+repr(binding)+'\ndef decode(payload):\n    return {}\n')
        evidence=args.out/('decoder-'+label)
        parser=argparse.ArgumentParser();board.run_options(parser)
        options=parser.parse_args([str(source),'--port','3-1','--decoder',str(decoder)]);options.evidence=evidence
        with patch.object(images,'inspect',return_value={'entry_guard':False,'descriptor':{},'generic':True}),\
             patch.object(images,'policy'),patch.object(images,'load',side_effect=selected_load),\
             contextlib.redirect_stdout(io.StringIO()):
            result=board.run_image(options,lambda *v: (_ for _ in ()).throw(AssertionError('opened board for wrong decoder binding')))
        assert result['outcome']=='refused-before-launch' and 'decoder BINDING' in result['first_failure']['detail'],result
        assert not result['launch_attempted']
        print('PASS decoder binding '+label+' refuses before device access')
    owner=board.Live(options,args.out,{})
    with patch.object(owner,'tx',side_effect=AssertionError('uploaded a changed backup')):
        try:owner.upload(0x41000000,source,expected_sha256='0'*64)
        except ValueError as error:assert 'sealed restoration' in str(error)
        else:raise AssertionError('changed saved source reached the transport')
    print('PASS saved source hash checked before sealed upload')
    plan=make_plan();plan['preserve_regions'].pop()
    try:images.validate_uploads(plan)
    except ValueError:pass
    else:raise AssertionError('omitted protected region accepted')
    plan=make_plan();plan['uploads']=[(0x48000000,source)]
    try:images.validate_uploads(plan)
    except ValueError:pass
    else:raise AssertionError('upload outside preserved DRAM accepted')
    print('PASS omitted extent and unprotected upload refused before uploads')



if __name__=='__main__':main()
