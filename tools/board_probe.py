"""Host admission and records for the native probe ABI; no device access."""
import hashlib
import io
from pathlib import Path
import secrets
import struct
from elftools.elf.elffile import ELFFile

MAGIC=0x3145424f52505353
# The launch record the runner writes at LAUNCH, which the probe admits before it runs (platform/a733/probe.c). The
# magic's value is the ABI's (SUNSTONE_PROBE_SESSION_MAGIC in include/sunstone_probe.h), which probe images encode.
LAUNCH_MAGIC=0x3153455342505353
RESULT_MAGIC=0x3153455242505353
COMPLETE=0x454e4f4442505353
LAUNCH=0x42004000
RECEIPT=0x42000080
# Version 2 (include/sunstone_probe.h): neither the marker nor the launch record carries a run length; the runner's
# --run-seconds is how long it waits for the probe.
FIELDS=('magic','version','bytes','watchdog_mode','launch_address','launch_bytes',
        'result_address','result_bytes','payload_address','payload_bytes','input_address','input_bytes','flags')
RETURNABLE=1
STORAGE_READ_ONLY=4
# An image that declares STORAGE_READ_ONLY passes the card write-path scan of
# tools/sd_read_only_scan.py, which checks/sd-read-only.py also runs: the marker of a core
# built with SUNXI_MMC_READ_ONLY (its command funnel refuses CMD24, CMD25 and CMD38), no
# write-path symbol and no call into one.
RESULT_FIELDS=('magic','version','bytes','epoch','generation','lease','status','payload_bytes','payload_hash',
               'cleanup','retired','start_ticks','end_ticks','failure_site','watchdog_mode','complete')


def load_scan():
    import importlib.util
    spec=importlib.util.spec_from_file_location('sd_read_only_scan',Path(__file__).with_name('sd_read_only_scan.py'))
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module);return module


def require(ok,text):
    if not ok:raise ValueError(text)


def fnv(data):
    value=0xcbf29ce484222325
    for byte in data:value=((value^byte)*0x100000001b3)&((1<<64)-1)
    return value


def inspect(image, usb_pool=None):
    """Admit image RAM, with the shared linked-arena validator for native USB only."""
    data=Path(image).read_bytes();elf=ELFFile(io.BytesIO(data))
    require(elf['e_machine']=='EM_AARCH64' and elf['e_entry']==0x41000000,'Probe entry must be AArch64 0x41000000.')
    table=elf.get_section_by_name('.symtab');symbols={};defined=set()
    for symbol in table.iter_symbols() if table else ():
        if symbol['st_shndx']!='SHN_UNDEF':defined.add(symbol.name)
        if symbol.name.startswith('sunstone_probe_') and symbol['st_shndx']!='SHN_UNDEF':
            require(symbol.name not in symbols,'Ambiguous probe symbol.');symbols[symbol.name]=symbol
        if symbol.name in ('__bss_start','__bss_end') and symbol['st_shndx']!='SHN_UNDEF':
            require(symbol.name not in symbols,'Ambiguous probe symbol.');symbols[symbol.name]=symbol
    marker=symbols.get('sunstone_probe_marker')
    require(marker is not None and marker['st_size']==104 and type(marker['st_shndx']) is int,'Missing immutable native probe marker.')
    section=elf.get_section(marker['st_shndx']);offset=marker['st_value']-section['sh_addr']
    require(section['sh_type']=='SHT_PROGBITS' and section['sh_flags']&2 and not section['sh_flags']&1 and
            0<=offset<=section['sh_size']-104,'Probe marker must be immutable allocated data.')
    require(any(p['p_type']=='PT_LOAD' and p['p_vaddr']<=marker['st_value'] and marker['st_value']+104<=p['p_vaddr']+p['p_filesz'] for p in elf.iter_segments()),'Probe marker has no file-backed load coverage.')
    m=dict(zip(FIELDS,struct.unpack('<13Q',section.data()[offset:offset+104])))
    require((m['magic'],m['version'],m['bytes'])==(MAGIC,2,104),'Unsupported native probe ABI.')
    require(m['flags'] in (RETURNABLE,RETURNABLE|STORAGE_READ_ONLY),'Probe requires power removal or lacks normal-return capability.')
    if m['flags']&STORAGE_READ_ONLY:
        problems=load_scan().scan(data)
        require(not problems,'Read-only storage probe fails the card write-path scan: '+'; '.join(problems))
    require(m['watchdog_mode']==0xb1 and
            (m['launch_address'],m['launch_bytes'],m['result_address'],m['result_bytes'])==
            (LAUNCH,128,RECEIPT,128),'Probe watchdog or launch/receipt geometry differs.')
    arena = usb_pool(elf) if usb_pool else None
    uploads=[]
    for p in elf.iter_segments():
        if p['p_type']!='PT_LOAD' or not p['p_memsz']:continue
        low,high=p['p_paddr'],p['p_paddr']+p['p_memsz']
        if not (0x41000000<=low<high<=0x41f00000):
            require(arena is not None, 'Probe load segment exceeds image RAM.')
            require((low, high, p['p_vaddr'], p['p_filesz'], p['p_flags']) ==
                    (arena['address'], arena['address']+arena['bytes'], arena['address'], 0, 6),
                    'Probe external load is not the linked USB arena.')
        else:
            require(low==p['p_vaddr'] and p['p_filesz']<=p['p_memsz'] and
                    p['p_flags']&3!=3,'Probe load segment exceeds image RAM.')
        require(not any(low<b and a<high for a,b in [(u['address'],u['end']) for u in uploads]),'Probe segments overlap.')
        uploads.append({'address':low,'end':high,'data':p.data()})
    require(uploads and any(p['address']<=0x41000000< p['address']+len(p['data']) for p in uploads),'Probe entry has no image bytes.')
    for name in ('begin','complete','return','fault','quiesce','restore_interrupts','rom'):
        s=symbols.get('sunstone_probe_'+name)
        require(s is not None and s['st_info']['bind']=='STB_GLOBAL' and s['st_info']['type']=='STT_FUNC' and
                s['st_size']>0 and type(s['st_shndx']) is int,'Probe requires a strong implementation of '+name+'.')
        section=elf.get_section(s['st_shndx'])
        require(section['sh_type']=='SHT_PROGBITS' and section['sh_flags']&6==6 and not section['sh_flags']&1 and section['sh_addr']<=s['st_value'] and s['st_value']+s['st_size']<=section['sh_addr']+section['sh_size'] and any(p['p_type']=='PT_LOAD' and p['p_flags']&7==5 and p['p_vaddr']<=s['st_value'] and s['st_value']+s['st_size']<=p['p_vaddr']+p['p_filesz'] for p in elf.iter_segments()),
                'Probe helper must reside in allocated executable code.')
    def object_at(name,address,size):
        s=symbols.get(name)
        require(s is not None and s['st_info']['bind']=='STB_GLOBAL' and s['st_info']['type']=='STT_OBJECT' and
                (s['st_value'],s['st_size'])==(address,size) and type(s['st_shndx']) is int,'Probe object differs: '+name)
        require(0x41000000<=address<address+size<=0x41f00000 and any(p['p_type']=='PT_LOAD' and p['p_flags']&7==6 and p['p_vaddr']<=address and address+size<=p['p_vaddr']+p['p_memsz'] for p in elf.iter_segments()),'Probe object lacks writable image-RAM load coverage.')
        section=elf.get_section(s['st_shndx'])
        require(section['sh_flags']&3==3 and section['sh_addr']<=address and address+size<=section['sh_addr']+section['sh_size'],
                'Probe object is outside allocated writable storage.')
    p,n=m['payload_address'],m['payload_bytes']
    require(0<n<=16*1024*1024,'Invalid probe payload capacity.')
    zeroed=False
    if not (0x42000100<=p<p+n<=0x42004000):
        require(0x41000000<=p<p+n<=0x41f00000,'Probe payload is outside admitted RAM.')
        object_at('sunstone_probe_payload',p,n)
        # A payload in .bss needs no zero upload: the image's startup clears __bss_start..__bss_end before kernel_main
        # (arch/aarch64/start.S), and the runner reads back only the bytes the receipt names.
        low,high=symbols.get('__bss_start'),symbols.get('__bss_end')
        zeroed=(elf.get_section(symbols['sunstone_probe_payload']['st_shndx'])['sh_type']=='SHT_NOBITS' and low is not None and
                high is not None and low['st_value']<=p and p+n<=high['st_value'])
    if m['input_bytes']:
        require(m['input_bytes']<=1024*1024,'Probe input too large.')
        object_at('sunstone_probe_input',m['input_address'],m['input_bytes'])
        require(not (p<m['input_address']+m['input_bytes'] and m['input_address']<p+n),'Probe input overlaps output.')
    else:require(m['input_address']==0,'Empty probe input must have address zero.')
    return {'marker':m,'uploads':uploads,'watchdog':{'mode':m['watchdog_mode']},
            'storage_read_only':bool(m['flags']&STORAGE_READ_ONLY),'payload_zeroed_by_image':zeroed}


# Boot-area writer probe input envelope (apps/sd-boot-write-probe/probe.h):
# u64 magic, u32 version(1), u32 reserved(0), u32 bounds_bytes, u32 extent_bytes,
# bounds[1000], extent[input_bytes - 1024].
BOOT_AREA_INPUT_MAGIC=0x3157425350445353
BOOT_AREA_HEADER_BYTES=24
BOOT_AREA_BOUNDS_CAPACITY=1000


def prepare(image,info,inputs,out,*,boot_area=False,staging=None):
    m=info['marker']
    if boot_area:
        min_bytes=BOOT_AREA_HEADER_BYTES+BOOT_AREA_BOUNDS_CAPACITY+512
        require(len(inputs)==2 and m['input_bytes']>=min_bytes,'Boot-area probe requires the bounds blob and raw-extent input.')
        b0,b1=Path(inputs[0]).read_bytes(),Path(inputs[1]).read_bytes()
        require(0<len(b0)<=BOOT_AREA_BOUNDS_CAPACITY,'Bounds blob exceeds boot-area probe input capacity.')
        extent_cap=m['input_bytes']-BOOT_AREA_HEADER_BYTES-BOOT_AREA_BOUNDS_CAPACITY
        require(512<len(b1)<=extent_cap,'Extent input exceeds boot-area probe input capacity.')
        value=(struct.pack('<Q4I',BOOT_AREA_INPUT_MAGIC,1,0,len(b0),len(b1))+
               b0.ljust(BOOT_AREA_BOUNDS_CAPACITY,b'\0')+b1.ljust(extent_cap,b'\0'))
    else:
        require(len(inputs)==(1 if m['input_bytes'] else 0),'Probe input count differs from its marker.')
        value=Path(inputs[0]).read_bytes() if inputs else b''
        require(len(value)==m['input_bytes'],'Probe input length differs from its marker.')
    out.mkdir(parents=True,exist_ok=False)
    epoch,generation,lease=[secrets.randbits(62)|1 for _ in range(3)]
    digest=hashlib.sha256(Path(image).read_bytes()).digest()
    raw=struct.pack('<8Q',LAUNCH_MAGIC,2,128,epoch,generation,lease,len(value),fnv(value))+digest+bytes(32)
    (out/'launch.bin').write_bytes(raw)
    uploads=[]
    for i,p in enumerate(info['uploads']):
        if p['data']:
            path=(staging or out)/f'segment-{i}.bin';path.write_bytes(p['data']);uploads.append((p['address'],path))
    if value:
        path=out/'input.bin';path.write_bytes(value);uploads.append((m['input_address'],path))
    zero=[] if info.get('payload_zeroed_by_image') else [('payload-zero',m['payload_address'],bytes(m['payload_bytes']))]
    for name,address,data in zero+[('receipt-zero',RECEIPT,bytes(128)),('mailbox-zero',LAUNCH+128,bytes(24)),
                                   ('launch',LAUNCH,raw)]:
        path=out/(name+'.bin');path.write_bytes(data);uploads.append((address,path))
    return {'epoch':epoch,'generation':generation,'lease':lease,'format':'native-probe','marker':m,
            'watchdog':info['watchdog'],'launch':['reset64','0x41000000'],'uploads':uploads}


def receipt(raw,plan):
    require(len(raw)==128,'Truncated probe receipt.')
    r=dict(zip(RESULT_FIELDS,struct.unpack('<16Q',raw)))
    require((r['magic'],r['version'],r['bytes'],r['epoch'],r['generation'],r['lease'],r['complete'])==
            (RESULT_MAGIC,1,128,plan['epoch'],plan['generation'],plan['lease'],COMPLETE),'Probe receipt is incomplete or belongs to another launch.')
    require(r['cleanup']==7 and r['retired']==0xfe and not r['failure_site'] and r['watchdog_mode']==0,
            'Probe receipt lacks complete cleanup/retirement.')
    require(r['payload_bytes']<=plan['marker']['payload_bytes'] and r['start_ticks']<=r['end_ticks'],
            'Probe receipt exceeds its payload bound or its counters run backwards.')
    return r
