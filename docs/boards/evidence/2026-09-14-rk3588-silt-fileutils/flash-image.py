import serial,select,os,time,subprocess,zlib,json,hashlib,re,struct
from pathlib import Path
from test_silt_ram import Session,test_session
from fileutils_cases import run_fileutils
root=Path('build-rk3588-sd/fileutils-board-v1');root.mkdir(exist_ok=True)
image=Path('build-rk3588-sd/images/silt-orangepi5-ultra-fileutils-v1.img');data=image.read_bytes();packed=Path(str(image)+'.gz');compressed=packed.read_bytes()
record={'image_sha256':hashlib.sha256(data).hexdigest(),'image_crc32':f'{zlib.crc32(data):08x}','bytes':len(data),'cpus':8}
def save():(root/'result.json').write_text(json.dumps(record,indent=2)+'\n')
save()
with serial.Serial('/dev/ttyUSB0',1500000,timeout=0,exclusive=True) as p,(root/'hardware.log').open('wb') as log:
 def read():return os.read(p.fileno(),65536) if select.select([p.fileno()],[],[],.1)[0] else b''
 def write(data):
  for c in data:p.write(bytes([c]));time.sleep(.002)
 s=Session(read,write,log)
 def cmd(text,timeout=30):
  s.write(text.encode()+b'\r');out=s.until(b'=> ',timeout)
  print(out[-500:].decode(errors='replace'),flush=True);return out
 def crc(address,size):
  out=cmd(f'crc32 {address:x} {size:x}');m=re.search(rb'==> ([0-9a-fA-F]{8})',out);assert m;return m[1].decode().lower()
 def dump(address,size):
  out=cmd(f'md.b {address:x} {size:x}')
  chunks=[]
  for line in out.splitlines():
   m=re.match(rb'([0-9a-fA-F]+): ((?:[0-9a-fA-F]{2} ){1,16})',line)
   if m:
    assert int(m[1],16)==address+sum(map(len,chunks))
    chunks.append(bytes.fromhex(m[2].decode()))
  result=b''.join(chunks);assert len(result)==size;return result
 cmd('');assert b'mmc1 is current device' in cmd('mmc dev 1')
 info=cmd('mmc info');assert b'Name: SK32G' in info and b'Manufacturer ID: 3' in info
 assert b'16384 blocks read: OK' in cmd('mmc read 38000000 20800 4000')
 record['old_root_crc32']=crc(0x38000000,0x800000)
 header=dump(0x38003000,512);assert header==bytes(512),'legacy journal requires replay before replacement'
 old=dump(0x38005400,8704);(root/'preserved-legacy-overlay.bin').write_bytes(old)
 check=bytearray(old);checksum=struct.unpack_from('<I',check,8)[0];check[8:12]=bytes(4)
 assert old[:4]==b'B5W1' and zlib.crc32(check)==checksum
 assert old[14]==1 and old[15]==0 and old[18]==11 and old[20:30]==b'sd-persist'
 length=struct.unpack_from('<H',old,12)[0];assert old[84:84+length]==b'SILT_SD_PERSIST_20260914\n'
 record['preserved_overlay_sha256']=hashlib.sha256(old).hexdigest();save()
 s.write(b'loady 10000000\r');s.until(b'Ready for binary (ymodem) download',10)
 os.set_blocking(p.fileno(),True)
 try:
  with (root/'ymodem.log').open('wb') as progress:
   r=subprocess.run(['sb','--ymodem','--binary','--1k',str(packed.resolve())],stdin=p.fileno(),stdout=p.fileno(),stderr=progress,timeout=240)
 finally:os.set_blocking(p.fileno(),False)
 assert r.returncode==0
 s.until(b'=> ',10);assert crc(0x10000000,len(compressed))==f'{zlib.crc32(compressed):08x}'
 assert b'Uncompressed size:' in cmd(f'unzip 10000000 20000000 {len(data):x}',40)
 assert crc(0x20000000,len(data))==record['image_crc32']
 sectors=len(data)//512
 assert f'{sectors} blocks written: OK'.encode() in cmd(f'mmc write 20000000 0 {sectors:x}',60)
 assert f'{sectors} blocks read: OK'.encode() in cmd(f'mmc read 30000000 0 {sectors:x}',60)
 assert crc(0x30000000,len(data))==record['image_crc32'];record['image_readback_verified']=True;save()
 # The legacy state parent has the fixed node 11 in both root manifests.
 assert b'17 blocks written: OK' in cmd('mmc write 38005400 2082a 11')
 assert b'17 blocks read: OK' in cmd('mmc read 39000000 2082a 11')
 assert crc(0x39000000,len(old))==f'{zlib.crc32(old):08x}';record['legacy_overlay_restored']=True;save()
 s.write(b'reset\r');record['baseline']=test_session(s,8,'sd');save()
 assert b'SILT_WRITABLE_TREE: ready' in s.output
 assert b'\nSILT_SD_PERSIST_20260914\n' in s.command('cat /var/lib/shell/sd-persist')
 record['marker_preserved']=True;save()
 record['fileutils']=run_fileutils(s,persistence=True);save()
 record['automatic_sd_boot']=b'Booting Silt from SD via SPI U-Boot' in s.output
 print(json.dumps(record,indent=2),flush=True)
