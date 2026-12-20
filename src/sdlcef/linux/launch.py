"""Pinned updater selection, exclusion and orderly single-runtime installation.

The packaging tool replaces CONTROL_PINS with hashes of the frozen public helpers.
No profile migration, alternate signing identity, automatic opening or rollback.
"""
import fcntl, hashlib, json, os, pathlib, stat, subprocess, sys

CONTROL_PINS = {}  # Filled only in the packaged launcher.
ROOT = pathlib.Path(__file__).absolute().parent

def regular(path):
    for p in (path,*path.parents):
        if p.is_symlink():raise ValueError('Linked installation path refused')
    info=path.stat()
    if not stat.S_ISREG(info.st_mode):raise ValueError('Nonregular installation file')
    return info

def lock(path):
    regular(path) if path.exists() else None
    fd=os.open(path,os.O_RDWR|os.O_CREAT|os.O_NOFOLLOW|os.O_CLOEXEC,0o600)
    fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB)
    return fd

def controls():
    if not CONTROL_PINS:raise ValueError('Unprepared launcher')
    for name,expected in CONTROL_PINS.items():
        file=ROOT/name;regular(file)
        with file.open('rb') as stream:
            if hashlib.file_digest(stream,'sha256').hexdigest()!=expected:raise ValueError('Updater helper checksum mismatch')

def refresh_launcher(root):
    """Promote the launcher from the verified runtime, keeping installed helper pins."""
    import ast, tempfile
    candidate=root/'runtime/launcher-template.py'
    if not candidate.exists():
        return
    target=root/'launch.py'
    if regular(candidate).st_size>65536 or regular(target).st_size>65536:
        raise ValueError('Launcher exceeds the size limit')
    source=candidate.read_text(encoding='utf-8')
    old=target.read_text(encoding='utf-8')
    prefix='CONTROL_PINS = '
    pins=[line for line in old.splitlines() if line.startswith(prefix)]
    placeholder=prefix+'{}'
    if len(pins)!=1 or pins[0].startswith(placeholder) or source.count(placeholder)!=1:
        raise ValueError('Launcher helper pins unavailable')
    pins=ast.literal_eval(pins[0][len(prefix):].strip())
    if not isinstance(pins,dict) or not pins:
        raise ValueError('Launcher helper pins unavailable')
    new=source.replace(placeholder,prefix+repr(pins),1)
    if new==old:
        return
    compile(new,str(target),'exec')
    with tempfile.NamedTemporaryFile(dir=root,prefix='.launch-',delete=False) as stage:
        temporary=pathlib.Path(stage.name)
        try:
            stage.write(new.encode('utf-8'))
            os.fchmod(stage.fileno(),0o644)
            stage.flush()
            os.fsync(stage.fileno())
            os.replace(temporary,target)
            fd=os.open(root,os.O_RDONLY|os.O_DIRECTORY)
            try: os.fsync(fd)
            finally: os.close(fd)
        finally:
            temporary.unlink(missing_ok=True)

def helper(operation):
    environment=dict(os.environ)
    for key in ('NODE_OPTIONS','NODE_PATH','LD_PRELOAD','LD_LIBRARY_PATH'):environment.pop(key,None)
    result=subprocess.run([str(ROOT/'updater/node'),'--no-addons',str(ROOT/'updater/production-runtime.cjs'),operation,str(ROOT)],stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,timeout=900,env=environment)
    if result.returncode or len(result.stdout)>3*1024**2:raise ValueError('Signed runtime verification or recovery failed')
    reply=json.loads(result.stdout)
    if not reply.get('ok'):raise ValueError('Signed updater refused the operation')
    return reply['data']

def update_notification(message, previous=None):
    """Use the desktop's notification area while the browser is closed."""
    environment={k:v for k,v in os.environ.items() if k not in ('LD_LIBRARY_PATH','LD_PRELOAD')}
    command=['/usr/bin/notify-send','--app-name=Qrazy','--print-id',
             '--expire-time=10000']
    if previous:
        command+=['--replace-id='+previous]
    try:
        result=subprocess.run(command+['Qrazy update',message],capture_output=True,text=True,timeout=3,env=environment)
        notification=result.stdout.strip()
        if result.returncode==0 and notification.isascii() and notification.isdecimal():
            return notification
    except (OSError,ValueError,subprocess.SubprocessError):
        pass
    return None

def update_dialog():
    # Keep the verified, bundled SDL mapped across the runtime swap.
    import ctypes
    try:
        dialog=ctypes.CDLL(str(ROOT/'runtime/libSDL3.so.0')).SDL_ShowSimpleMessageBox
        dialog.argtypes=[ctypes.c_uint32,ctypes.c_char_p,ctypes.c_char_p,ctypes.c_void_p]
        dialog.restype=ctypes.c_bool
        return dialog
    except (OSError,AttributeError):
        return None

def show_update_result(dialog, notification, message, failed):
    """Show an acknowledgement even when desktop notifications are suppressed."""
    if dialog is not None and dialog(0x10 if failed else 0x40,b'Qrazy update',message.encode(),None):
        return
    environment={k:v for k,v in os.environ.items() if k not in ('LD_LIBRARY_PATH','LD_PRELOAD')}
    for command in (
        ['/usr/bin/kdialog','--title','Qrazy update','--error' if failed else '--msgbox',message],
        ['/usr/bin/zenity','--title=Qrazy update','--error' if failed else '--info','--text='+message],
    ):
        try:
            result=subprocess.run(command,env=environment,stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
            # Closing the dialog via Escape or the title bar also acknowledges it.
            if result.returncode==0 or (result.returncode==1 and not result.stderr):
                return
        except OSError:
            pass
    update_notification(message,notification)

def install_update(profile, version):
    dialog=update_dialog()
    notification=update_notification('Installing and verifying the update. Please wait before reopening Qrazy.')
    error=None
    try:
        worker_lock=lock(profile/'desktop-worker.lock')
        try:
            helper('install')
            installed=helper('verify')['manifest']['version']
            if installed==version:
                raise ValueError('The installed version did not change')
            refresh_launcher(ROOT)
        finally:
            os.close(worker_lock)
    except Exception as failure:
        error=failure
    if error is None:
        message=f'Qrazy {installed} is installed. You can reopen Qrazy now.'
    else:
        message='The update did not finish. Open Qrazy again to recover the installation.'
    return dialog,notification,message,error

def run_logged(command, profile, **kwargs):
    """Bounded private diagnostics; subprocess crashes are never a clean exit."""
    import select, time
    log=profile/'launch.log';previous=profile/'launch.previous.log'
    if log.exists():
        regular(log)
        if previous.exists():regular(previous)
        if previous.is_symlink():raise ValueError('Linked diagnostic log refused')
        os.replace(log,previous)
    fd=os.open(log,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW|os.O_CLOEXEC,0o600)
    fatal=False;tail=b'';size=0
    with os.fdopen(fd,'wb',buffering=0) as stream:
        with subprocess.Popen(command,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,**kwargs) as process:
            # A descendant may inherit stderr. Drain final diagnostics without
            # holding the installation locks indefinitely after the host exits.
            drain_until=None
            reader=select.poll()
            reader.register(process.stdout,select.POLLIN)
            while True:
                if drain_until is None and process.poll() is not None:
                    drain_until=time.monotonic()+0.25
                if drain_until is not None and time.monotonic()>=drain_until:break
                if not reader.poll(100):continue
                block=process.stdout.read1(65536)
                if not block:break
                scan=tail+block
                if any(marker in scan for marker in (b'stack smashing detected',b':FATAL:',b'QRAZY renderer terminated')):fatal=True
                tail=scan[-128:]
                if size+len(block)>8*1024**2:
                    stream.seek(0);stream.truncate();size=0
                stream.write(block);size+=len(block)
            code=process.wait()
    if fatal:
        raise ValueError('A browser subprocess failed. Keep this folder and report '+str(log))
    return code

def main():
    if sys.argv[1:]:raise ValueError('Launch arguments refused')
    os.umask(0o077)
    controls()
    profile=ROOT/'profile-sdlcef-linux'
    if profile.is_symlink():raise ValueError('Linked profile refused')
    profile.mkdir(mode=0o700,exist_ok=True)
    install_lock=lock(ROOT/'updater/install.lock')
    host_lock=lock(profile/'host.lock')
    # Recovery/verification may touch runtimes only with all live users excluded.
    worker_lock=lock(profile/'desktop-worker.lock')
    try:
        selected=helper('verify')
        refresh_launcher(ROOT)
    finally:
        os.close(worker_lock)
    version=selected['manifest']['version']
    if os.environ.get('XDG_SESSION_TYPE')!='wayland' or not os.environ.get('WAYLAND_DISPLAY'):
        raise ValueError('A native Wayland desktop session is required; Xorg is not supported')
    environment=dict(os.environ,QRAZY_ROOT=str(ROOT),QRAZY_LOCK_FD=str(host_lock),QRAZY_INSTALLED_VERSION=version,SDL_VIDEO_DRIVER='wayland',LD_LIBRARY_PATH=str(ROOT/'runtime'))
    for key in ('LD_PRELOAD','NODE_OPTIONS','NODE_PATH','QRAZY_PROTOTYPE_ROOT','QRAZY_PROTOTYPE_LOCK_FD'):environment.pop(key,None)
    # Keep both locks while replacing the exited runtime. Installation stays a separate action.
    while True:
        code=run_logged([str(ROOT/'runtime/qrazy-sdl-cef')],profile,cwd=ROOT/'runtime',env=environment,pass_fds=(host_lock,))
        if code!=43:break
    outcome=None
    if code==42:
        outcome=install_update(profile,version)
    elif code:
        raise ValueError('Qrazy exited with code '+str(code)+'. Keep this folder and report '+str(profile/'launch.log'))
    os.close(host_lock);os.close(install_lock)
    if outcome is not None:
        dialog,notification,message,error=outcome
        print(message, file=sys.stderr if error else sys.stdout)
        show_update_result(dialog,notification,message,error is not None)
        if error is not None:
            raise ValueError('Update installation did not complete: '+str(error)) from error

if __name__=='__main__':
    try:main()
    except Exception as error:
        print('Qrazy: '+(str(error) if isinstance(error,ValueError) else 'Installation/profile unavailable or in use. Close the existing client; preserve this folder.'),file=sys.stderr)
        raise SystemExit(1)
