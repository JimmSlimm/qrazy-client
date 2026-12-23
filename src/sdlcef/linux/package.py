import pathlib,shutil,hashlib,json,urllib.request,tarfile,zipfile,os,re,subprocess
import argparse
parser=argparse.ArgumentParser(description='Prepare an unsigned Linux candidate using retained dependencies; no system installation or publication')
parser.add_argument('--workspace',required=True);parser.add_argument('--dependencies',required=True)
parser.add_argument('--version',required=True);parser.add_argument('--sequence',required=True,type=int)
parser.add_argument('--notes-file',help='Finalized release notes; replaces the packaged CHANGES.txt')
parser.add_argument('--native-core',type=pathlib.Path,help='Linux core to bundle as the startup fallback')
parser.add_argument('--native-core-manifest',type=pathlib.Path,help='Publisher manifest for the bundled Linux core')
args=parser.parse_args()
assert re.fullmatch(r'(0|[1-9][0-9]{0,5})[.](0|[1-9][0-9]{0,5})[.](0|[1-9][0-9]{0,5})',args.version) and args.sequence>0
root=pathlib.Path(args.workspace).resolve();old=pathlib.Path(args.dependencies).resolve()
linux=pathlib.Path(__file__).resolve().parent;source=linux.parent;out=root/'out';out.mkdir(exist_ok=True)
def sha(p):
 with p.open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()
cache=root/'build/CMakeCache.txt'
build_options=cache.read_text().splitlines() if cache.is_file() else []
native='QRAZY_NATIVE_VULKAN:BOOL=ON' in build_options
if native or args.native_core or args.native_core_manifest:
 if not args.native_core or not args.native_core_manifest:
  parser.error('Native packages require --native-core and --native-core-manifest')
 manifest=json.loads(args.native_core_manifest.read_text())
 platform=manifest['files']['linux-x64']
 core_build=manifest['build']
 interface=json.loads((source.parent/'nativeclient/interface/manifest.json').read_text())['interfaceVersion']
 if (manifest['interfaceVersion']!=interface or type(core_build) is not int or not 1<=core_build<10**15
     or args.native_core.suffix!='.so' or args.native_core.stat().st_size!=platform['size']
     or sha(args.native_core)!=platform['sha256']):
  parser.error('The bundled Linux core must match its interface-%d manifest entry'%interface)
target=out/('Qrazy-SDLCEF-linux-x64-'+args.version);target.mkdir() # Refuse rebuilding a used/prepared candidate.
runtime=target/'runtime';runtime.mkdir();control=target/'updater';control.mkdir()
cef=pathlib.Path((old/'cef-path.txt').read_text().strip())
for p in (cef/'Release').iterdir():
 if p.is_file() and p.name!='chrome-sandbox':shutil.copyfile(p,runtime/p.name)
for p in (cef/'Resources').iterdir():
 if p.is_dir():shutil.copytree(p,runtime/p.name)
 else:shutil.copyfile(p,runtime/p.name)
shutil.copyfile(old/'deps/baseline/sdl/lib/libSDL3.so.0.4.18',runtime/'libSDL3.so.0')
# Stock SDL can wait forever on a PipeWire stream (frozen client after an output change).
if b'QRAZY: Pipewire stream did not start in time' not in (runtime/'libSDL3.so.0').read_bytes():raise SystemExit('The bundled SDL3 lacks the PipeWire timeout patch')
if native:
 # A video-only SDL builds and runs, but every native game sound is silently lost.
 blob=(runtime/'libSDL3.so.0').read_bytes()
 missing=[n for n in (b'libpulse.so.0',b'libpipewire-0.3.so.0',b'libasound.so.2') if n not in blob]
 if missing:raise SystemExit('The bundled SDL3 lacks audio backends: '+b', '.join(missing).decode())
shutil.copyfile(source/'update-notice.cjs',runtime/'update-notice.cjs')
shutil.copyfile(source/'update-download.cjs',runtime/'update-download.cjs')
shutil.copyfile(linux.parent/'bridge.js',runtime/'bridge.js')
for name in ('desktop_backend.py','SYSTEM-REQUIREMENTS.txt','CHANGES.txt'):shutil.copyfile(linux/name,runtime/name)
shutil.copyfile(source.parent/'assets/qrazy.png',runtime/'qrazy.png')
notes=pathlib.Path(args.notes_file).read_text() if args.notes_file else (linux/'CHANGES.txt').read_text()
(runtime/'CHANGES.txt').write_text(notes)
shutil.copyfile(root/'build/qrazy-sdl-cef',runtime/'qrazy-sdl-cef')
if args.native_core:
 native_source=source.parent/'nativeclient'
 shutil.copytree(native_source/'assets',runtime/'native-assets')
 shutil.copytree(native_source/'licences',runtime/'native-licences')
 # libmpg123 (LGPL 2.1, loaded as a separate library) ships beside the client; libcurl is linked in statically.
 system=old/'deps/baseline/sysroot/usr'
 shutil.copyfile(system/'lib/x86_64-linux-gnu/libmpg123.so.0',runtime/'libmpg123.so.0')
 shutil.copyfile(system/'share/doc/libmpg123-0/copyright',runtime/'native-licences/libmpg123-copyright.txt')
 (runtime/'native-licences/libmpg123-source.txt').write_text('libmpg123.so.0 is the unmodified Debian 12 build (package mpg123 1.31.2-1+deb12u1).\nSource: https://snapshot.debian.org/package/mpg123/1.31.2-1%2Bdeb12u1/\n')
 shutil.copyfile(root/'build-curl/source/curl-8.23.0/COPYING',runtime/'native-licences/curl-LICENSE.txt')
licenses=runtime/'licenses';licenses.mkdir()
for src,name in [(cef/'LICENSE.txt','CEF-LICENSE.txt'),(cef/'CREDITS.html','CEF-CREDITS.html'),(old/'deps/baseline/sdl/share/licenses/SDL3/LICENSE.txt','SDL3-LICENSE.txt'),(old/'PROJECT-LICENSE.txt','PROJECT-LICENSE.txt')]:shutil.copyfile(src,licenses/name)
for p in runtime.rglob('*'):
 if p.is_file():p.chmod(0o755 if p.name=='qrazy-sdl-cef' or '.so' in p.name else 0o644)
lock=json.loads((linux/'node-lock.json').read_text());archive=root/lock['name']
if not archive.exists():
 with urllib.request.urlopen(lock['url'],timeout=45) as response,archive.open('xb') as dest:shutil.copyfileobj(response,dest)
assert sha(archive)==lock['sha256']
with tarfile.open(archive,'r:xz') as tar:
 for suffix,dest in [('bin/node',control/'node'),('LICENSE',control/'NODE-LICENSE.txt')]:
  member=tar.getmember('node-v22.23.3-linux-x64/'+suffix)
  assert member.isfile()
  with tar.extractfile(member) as f,dest.open('xb') as stream:shutil.copyfileobj(f,stream)
(control/'node').chmod(0o755);(control/'NODE-LICENSE.txt').chmod(0o644)
for name in ('production-runtime.cjs','production-release.cjs','release-public.pem'):shutil.copyfile(source/name,control/name);(control/name).chmod(0o644)
subprocess.run([str(control/'node'),'--version'],check=True)
if args.native_core:
 subprocess.run([str(control/'node'),str(source.parent/'bundle-core.cjs'),str(args.native_core.resolve()),
                 str(runtime),'--build',str(core_build)],check=True)
pins={p.relative_to(target).as_posix():sha(p) for p in control.iterdir()}
template=(linux/'launch.py').read_text()
if 'QRAZY_LOCALHOST_SMOKE:BOOL=ON' in build_options:
 template=template.replace("profile=ROOT/'profile-sdlcef-linux'", "profile=ROOT/'profile-sdlcef-linux-dev'")
(runtime/'launcher-template.py').write_text(template)
(runtime/'launcher-template.py').chmod(0o644)
inventory=[]
for p in sorted(runtime.rglob('*')):
 if p.is_file():inventory.append(dict(path=p.relative_to(runtime).as_posix(),size=p.stat().st_size,sha256=sha(p),mode=493 if p.stat().st_mode&0o111 else 420))
asset=out/('Qrazy-SDLCEF-linux-x64-AUTO-UPDATER-ONLY-'+args.version+'.zip')
with zipfile.ZipFile(asset,'x',zipfile.ZIP_DEFLATED,compresslevel=6,allowZip64=False) as z:
 for f in inventory:
  p=runtime/f['path'];info=zipfile.ZipInfo(f['path'],(2026,10,8,0,0,0));info.external_attr=(0o100000|f['mode'])<<16;info.compress_type=zipfile.ZIP_DEFLATED
  with p.open('rb') as stream,z.open(info,'w') as dest:shutil.copyfileobj(stream,dest)
manifest=dict(schema='qrazy-sdlcef-release-v1',product='qrazy-sdlcef',platform='linux-x64',channel='stable',version=args.version,sequence=args.sequence,notes=notes,files=inventory,asset=dict(name=asset.name,size=asset.stat().st_size,sha256=sha(asset)))
(out/'runtime-manifest.json').write_text(json.dumps(manifest,separators=(',',':')))
launch=template.replace('CONTROL_PINS = {}', 'CONTROL_PINS = '+repr(pins), 1)
(target/'launch.py').write_text(launch);(target/'launch.py').chmod(0o644)
shutil.copyfile(linux/'launch.sh',target/'launch.sh');(target/'launch.sh').chmod(0o755)
shutil.copyfile(linux/'SYSTEM-REQUIREMENTS.txt',target/'SYSTEM-REQUIREMENTS.txt');(target/'SYSTEM-REQUIREMENTS.txt').chmod(0o644)
provenance={'baselineLockSHA256':sha(old/'deps/baseline/lock.json'),'cef':json.loads((old/'cef-distribution.json').read_text()),'node':lock,'nativeSHA256':sha(runtime/'qrazy-sdl-cef'),'sourceFiles':{p.relative_to(source).as_posix():sha(p) for p in source.rglob('*') if p.is_file() and '__pycache__' not in p.parts},'scope':'Retained VM/dependencies; no independent clean build or GUI/clean-system/hardware acceptance'}
(out/'BUILD-PROVENANCE.json').write_text(json.dumps(provenance,indent=2)+'\n')
print(json.dumps(manifest['asset']))
