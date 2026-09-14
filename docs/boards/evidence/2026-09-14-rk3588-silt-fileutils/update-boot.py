import serial,select,os,time,subprocess,zlib,json,hashlib,re,gzip
from pathlib import Path
import sys
sys.path.insert(0, "/home/cv2/CLionProjects/silt-os/tools")
from test_silt_ram import Session,test_session
from fileutils_cases import run_fileutils
root=Path('build-rk3588-sd/fileutils-final-board');root.mkdir(exist_ok=True)
image=Path('build-rk3588-sd/images/silt-orangepi5-ultra-fileutils-final.img');full=image.read_bytes();data=full[:133120*512]
packed=root/'boot-prefix.img.gz';compressed=gzip.compress(data,mtime=0);packed.write_bytes(compressed)
record={'image_sha256':hashlib.sha256(full).hexdigest(),'kernel_sha256':hashlib.sha256(Path('build-rk3588-sd/neva-Image').read_bytes()).hexdigest(),'boot_prefix_crc32':f'{zlib.crc32(data):08x}','boot_prefix_bytes':len(data),'cpus':8}
def save():(root/'result.json').write_text(json.dumps(record,indent=2)+'\n')
save()
with serial.Serial('/dev/ttyUSB0',1500000,timeout=0,exclusive=True) as p,(root/'hardware.log').open('wb') as log:
 def read():return os.read(p.fileno(),65536) if select.select([p.fileno()],[],[],.1)[0] else b''
 def write(data):
  for c in data:p.write(bytes([c]));time.sleep(.002)
 s=Session(read,write,log)
 def cmd(text,timeout=30):
  s.write(text.encode()+b'\r');out=s.until(b'=> ',timeout);print(out[-500:].decode(errors='replace'),flush=True);return out
 def crc(address,size):
  out=cmd(f'crc32 {address:x} {size:x}');m=re.search(rb'==> ([0-9a-fA-F]{8})',out);assert m;return m[1].decode().lower()
 cmd('',5);assert b'mmc1 is current device' in cmd('mmc dev 1')
 info=cmd('mmc info');assert b'Name: SK32G' in info and b'Manufacturer ID: 3' in info
 assert b'16384 blocks read: OK' in cmd('mmc read 38000000 20800 4000')
 record['root_crc32_before']=crc(0x38000000,0x800000);save()
 s.write(b'loady 10000000\r');s.until(b'Ready for binary (ymodem) download',10)
 os.set_blocking(p.fileno(),True)
 try:
  with (root/'ymodem.log').open('wb') as progress:
   r=subprocess.run(['sb','--ymodem','--binary','--1k',str(packed.resolve())],stdin=p.fileno(),stdout=p.fileno(),stderr=progress,timeout=240)
 finally:os.set_blocking(p.fileno(),False)
 assert r.returncode==0
 s.until(b'=> ',10);assert crc(0x10000000,len(compressed))==f'{zlib.crc32(compressed):08x}'
 assert b'Uncompressed size:' in cmd(f'unzip 10000000 20000000 {len(data):x}',40)
 assert crc(0x20000000,len(data))==record['boot_prefix_crc32']
 assert b'133120 blocks written: OK' in cmd('mmc write 20000000 0 20800',60)
 assert b'133120 blocks read: OK' in cmd('mmc read 30000000 0 20800',60)
 assert crc(0x30000000,len(data))==record['boot_prefix_crc32'];record['boot_readback_verified']=True;save()
 assert b'16384 blocks read: OK' in cmd('mmc read 38000000 20800 4000')
 record['root_crc32_after']=crc(0x38000000,0x800000)
 assert record['root_crc32_before']==record['root_crc32_after'];record['root_preserved']=True;save()
 s.write(b'reset\r');record['baseline']=test_session(s,8,'sd');save()
 assert b'SILT_WRITABLE_TREE: ready' in s.output
 for path,expected in [('sd-persist','SILT_SD_PERSIST_20260914'),('utils/b','FILEUTILS_DATA'),('utils/editor','VI_SD_SAVED')]:
  out=s.command('cat /var/lib/shell/'+path)
  assert ('\n'+expected+'\n').encode() in out,(path,out)
 out=s.command('test -d /var/lib/shell/utils; echo dir=$?; test -e /var/lib/shell/utils/child; echo removed=$?')
 assert b'\ndir=0\nremoved=1\n' in out
 record['reboot_persistence']=['original marker','directory','copied file','vi file','deleted directory absent'];save()
 out=s.command('rm /var/lib/shell/utils/b /var/lib/shell/utils/editor; rmdir /var/lib/shell/utils; echo clean=$?')
 assert b'\nclean=0\n' in out
 record['fileutils']=run_fileutils(s,persistence=True);save()
 record['automatic_sd_boot']=b'Booting Silt from SD via SPI U-Boot' in s.output
 record['final_health']=s.command('cd /var/lib/shell; ls utils; meminfo; echo SD_FILEUTILS_READY').decode()
 assert b'\nSD_FILEUTILS_READY\n' in record['final_health'].encode()
 save();print(json.dumps(record,indent=2),flush=True)
