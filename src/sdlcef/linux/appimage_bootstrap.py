"""AppImage entry point: one writable installation, signed runtime updates."""
import base64, fcntl, hashlib, json, os, pathlib, shutil, stat, subprocess, sys, tempfile

INVENTORY = []  # Filled by package-appimage.py; no profile contents.

def no_links(path):
    for item in (path, *path.parents):
        if item.is_symlink():
            raise ValueError('Linked installation path refused')

def verify(root, files):
    for entry in files:
        file = root / entry['path']
        no_links(file)
        info = file.stat()
        if not stat.S_ISREG(info.st_mode) or info.st_size != entry['size']:
            raise ValueError('AppImage installation inventory differs')
        with file.open('rb') as stream:
            if hashlib.file_digest(stream, 'sha256').hexdigest() != entry['sha256']:
                raise ValueError('AppImage installation checksum differs')

def notify(message):
    """There is no terminal when an AppImage is double-clicked."""
    print('Qrazy: ' + message, file=sys.stderr)
    environment = {k: v for k, v in os.environ.items() if k not in ('LD_LIBRARY_PATH', 'LD_PRELOAD')}
    for command in (['/usr/bin/notify-send', '--app-name=Qrazy', 'Qrazy', message],
                    ['/usr/bin/kdialog', '--title', 'Qrazy', '--passivepopup', message, '10']):
        try:
            if subprocess.run(command, env=environment, timeout=5, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
                return
        except (OSError, subprocess.SubprocessError):
            pass

def running(root):
    try:
        fd = os.open(root / 'profile-sdlcef-linux/host.lock', os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC)
    except FileNotFoundError:
        return False
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return False
    except BlockingIOError:
        return True
    finally:
        os.close(fd)

def version(root):
    """The version a folder holds, or None when it cannot be read; only used to word a message."""
    try:
        manifest = json.loads(base64.b64decode(json.loads((root / 'updater/current.json').read_bytes())['payload']))
        return tuple(int(part) for part in manifest['version'].split('.'))
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return None

def lock(path):
    fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        raise
    return fd

def unpack(source, data):
    """A complete, verified copy of the packaged files in a new folder beside the installation."""
    verify(source, INVENTORY)
    if shutil.disk_usage(data).free < sum(f['size'] for f in INVENTORY) + 1024**3:
        raise ValueError('Keep at least 1 GiB free after installation')
    temporary = pathlib.Path(tempfile.mkdtemp(prefix='.qrazy-sdlcef-install-', dir=data))
    try:
        for entry in INVENTORY:
            target = temporary / entry['path']
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source / entry['path'], target)
            target.chmod(entry['mode'])
        verify(temporary, INVENTORY)
    except BaseException:
        shutil.rmtree(temporary)
        raise
    return temporary

def finish_upgrade(root, backup):
    """Also completes an upgrade that was interrupted. Profiles are only ever renamed, never copied or removed."""
    if not backup.exists():
        return
    no_links(backup)
    if not root.exists():
        os.rename(backup, root)  # Stopped between the two renames: the old installation returns.
        return
    for profile in list(backup.glob('profile-*')):
        if not (root / profile.name).exists():
            os.rename(profile, root / profile.name)
    if not list(backup.glob('profile-*')):
        shutil.rmtree(backup, ignore_errors=True)  # Only old program files are left.

def upgrade(source, data, root, backup):
    if backup.exists():
        raise ValueError('An earlier upgrade left a profile in ' + str(backup) + '; move it elsewhere first')
    held = []
    temporary = None
    try:
        # The same locks the installed launcher holds while it runs.
        for name in ('updater/install.lock', 'profile-sdlcef-linux/host.lock'):
            if (root / name).parent.is_dir():
                held.append(lock(root / name))
        temporary = unpack(source, data)
        os.rename(root, backup)
        try:
            os.rename(temporary, root)
        except OSError:
            os.rename(backup, root)
            raise
        finish_upgrade(root, backup)
    finally:
        if temporary and temporary.exists():
            shutil.rmtree(temporary)
        for fd in held:
            os.close(fd)

def main():
    if sys.argv[1:] or not INVENTORY:
        raise ValueError('Unprepared AppImage or unsupported arguments')
    os.umask(0o077)
    source = pathlib.Path(__file__).absolute().parent / 'payload'
    data = pathlib.Path(os.environ.get('XDG_DATA_HOME', str(pathlib.Path.home() / '.local/share')))
    if not data.is_absolute():
        raise ValueError('XDG_DATA_HOME must be absolute')
    no_links(data)
    data.mkdir(parents=True, exist_ok=True)
    root = data / 'qrazy-sdlcef'
    no_links(root)
    fd = os.open(data / '.qrazy-sdlcef-bootstrap.lock', os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        backup = data / 'qrazy-sdlcef.upgrade-backup'
        finish_upgrade(root, backup)
        if not root.exists():
            os.rename(unpack(source, data), root)
        if running(root):
            notify('Qrazy is already running.')
            return
        installed, offered = version(root), version(source)
        # A newer download replaces the whole installation and keeps the profile.
        # A newer installation is never overwritten.
        if installed and offered and offered < installed:
            # The installed launcher verifies itself; these files are from another release.
            notify('Version %s is already installed, so this older download (%s) starts that one instead.'
                   % ('.'.join(map(str, installed)), '.'.join(map(str, offered))))
        elif installed and offered and offered > installed:
            notify('Updating to version %s. Your settings and downloads are kept.' % '.'.join(map(str, offered)))
            upgrade(source, data, root, backup)
        else:
            verify(root, [f for f in INVENTORY if not f['path'].startswith('runtime/') and f['path'] != 'updater/current.json'])
    finally:
        os.close(fd)
    os.execv('/usr/bin/python3', ['/usr/bin/python3', str(root / 'launch.py')])

if __name__ == '__main__':
    try:
        main()
    except BlockingIOError:
        notify('Qrazy is already starting.')
        raise SystemExit(1)
    except Exception as error:
        notify(str(error) + '. Keep the installation and profile intact.')
        raise SystemExit(1)
