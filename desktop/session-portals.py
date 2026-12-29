# SPDX-License-Identifier: GPL-3.0-or-later
"""Session-local portal routing. The only bus we update is our own login's
dbus-run-session child. No user service, global configuration or systemd import.
"""
import os
import re
import shutil
import socket
import stat
import struct
import subprocess
import tempfile
import time
from pathlib import Path

HERE=Path(__file__).resolve().parent
BUS=re.compile(r'unix:path=(/tmp/dbus-[a-zA-Z0-9]{6,32})(?:,guid=[a-fA-F0-9]{32})?')
ADDRESS='DBUS_SESSION_BUS_ADDRESS'
ACTIVATE=('DISPLAY','WAYLAND_DISPLAY','XAUTHORITY','XDG_CURRENT_DESKTOP',
          'XDG_SESSION_DESKTOP','XDG_SESSION_TYPE','XDG_RUNTIME_DIR',
          'GDK_BACKEND','QT_QPA_PLATFORM','HYPRLAND_INSTANCE_SIGNATURE')
XDPH='org.freedesktop.impl.portal.desktop.hyprland'
GTK='org.freedesktop.impl.portal.desktop.gtk'
FRONT='org.freedesktop.portal.Desktop'
NOTIF='org.freedesktop.Notifications'
def _portal_bin(name):
    for base in ('/usr/libexec', '/usr/lib'):
        path = os.path.join(base, name)
        if os.access(path, os.X_OK):
            return path
    return os.path.join('/usr/libexec', name)

BINS={XDPH:_portal_bin('xdg-desktop-portal-hyprland'),
      GTK:_portal_bin('xdg-desktop-portal-gtk'),
      FRONT:_portal_bin('xdg-desktop-portal')}
SILENT=dict(stdin=subprocess.DEVNULL,stderr=subprocess.DEVNULL,close_fds=True)

def private_dir(p):
    s=p.lstat()
    return p.is_absolute() and p.resolve()==p and stat.S_ISDIR(s.st_mode) and s.st_uid==os.getuid() and not s.st_mode&0o077

def owned_socket(path):
    st=path.lstat()
    return stat.S_ISSOCK(st.st_mode) and st.st_uid==os.getuid()

def parent_pid(pid):
    return int(Path('/proc',str(pid),'stat').read_text().rsplit(') ',1)[1].split()[1])

def private_bus(env):
    """Check both the address and process ancestry before any bus operation."""
    if env.get('XDG_SESSION_DESKTOP')!='Tuxintosh' or env.get('TUX_PRIVATE_BUS')!='1':return False
    if 'Hyprland' not in env.get('XDG_CURRENT_DESKTOP','').split(':'):return False
    m=BUS.fullmatch(env.get(ADDRESS,''))
    if not m:return False
    try:
        path=Path(m[1])
        if not owned_socket(path) or path.resolve()!=path:return False
        with socket.socket(socket.AF_UNIX,socket.SOCK_STREAM) as s:
            s.settimeout(.12)
            s.connect(str(path))
            pid,uid,_=struct.unpack('3i',s.getsockopt(socket.SOL_SOCKET,socket.SO_PEERCRED,12))
        if uid!=os.getuid() or pid<=1:return False
        if not Path('/proc',str(pid),'exe').samefile('/usr/bin/dbus-daemon'):return False
        owner=parent_pid(pid)
        if owner<=1 or not Path('/proc',str(owner),'exe').samefile('/usr/bin/dbus-run-session'):return False
        here=os.getpid()
        for _ in range(40):
            here=parent_pid(here)
            if here==owner:return True
            if here<=1:break
    except (OSError,ValueError,IndexError,RuntimeError):pass
    return False

def clean(source):
    env=source.copy()
    for k in ('WAYLAND_SOCKET','DBUS_STARTER_ADDRESS','DBUS_STARTER_BUS_TYPE','DBUS_SESSION_BUS_PID',
              'GTK_USE_PORTAL','XDG_ACTIVATION_TOKEN','DESKTOP_STARTUP_ID','XDG_DESKTOP_PORTAL_DIR',
              'QT_QPA_PLATFORMTHEME','TUX_PICKER_WAYLAND','TUX_PICKER_DISPLAY',
              'SUDO_ASKPASS','TUXINTOSH_CONSENT_DIR','TUXINTOSH_CONSENT_WAYLAND'):
        env.pop(k,None)
    return env

def activation(env):
    # Never --systemd/--all. Empty values erase a previous boot's display.
    args=['/usr/bin/dbus-update-activation-environment',*(k+'='+env.get(k,'') for k in ACTIVATE)]
    subprocess.run(args,env=env,stdout=subprocess.DEVNULL,timeout=.65,check=True,**SILENT)

def stop(p):
    if p is None or p.poll() is not None:return
    try:
        p.terminate()
        try:p.wait(timeout=.45)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=.35)
    except (OSError,subprocess.TimeoutExpired):pass

def sole_login(env):
    """Only route an exclusive, local Tuxintosh graphical login this way."""
    sid = env.get('XDG_SESSION_ID', '')
    if not re.fullmatch('[A-Za-z0-9_-]+', sid):
        return False
    uid = str(os.getuid())
    def query(*parts):
        return subprocess.check_output(['/usr/bin/loginctl', '--no-pager', *parts],
            stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1, text=True)
    props = dict(s.split('=',1) for s in query('show-session','self','-p','Id','-p','User',
        '-p','Type','-p','Remote','-p','Class','-p','Active').splitlines() if '=' in s)
    if any(props.get(k) != v for k,v in dict(Id=sid,User=uid,Type='wayland',
                                             Remote='no',Class='user',Active='yes').items()):
        return False
    rows = [line.split() for line in query('list-sessions','--no-legend').splitlines()]
    return [row[0] for row in rows if len(row)>1 and row[1]==uid] == [sid]


def login_bus(env):
    """Use the normal per-user service bus. Never move or replace an existing portal.

    The display manager starts the login keyring here. Private session buses
    cannot see it, even though disk-backed account lists are shared.
    """
    if env.get('TUX_PRIVATE_APP_BUS') == '1':
        return None
    try:
        runtime = Path(env['XDG_RUNTIME_DIR'])
        if runtime != Path('/run/user')/str(os.getuid()) or not private_dir(runtime):
            return None
        endpoint = runtime/'bus'
        if not owned_socket(endpoint) or not sole_login(env):
            return None
        address = 'unix:path='+str(endpoint)
        # Only query public service ownership. Do not activate a keyring,
        # examine its contents, or modify the user bus's activation environment.
        names = subprocess.check_output(['/usr/bin/dbus-send','--bus='+address,
            '--print-reply=literal','--reply-timeout=500','--dest=org.freedesktop.DBus',
            '/org/freedesktop/DBus','org.freedesktop.DBus.ListNames'], env=env,
            stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1, text=True).split()
        if 'org.freedesktop.DBus' not in names or any(n in names for n in BINS):
            return None
        return address
    except (OSError,KeyError,ValueError,subprocess.SubprocessError):
        return None


class SessionPortals:
    def __init__(self,host_env,nested_env,run_dir):
        self.host=clean(host_env)
        self.nested=clean(nested_env)
        self.run=Path(run_dir)
        self.children={}
        self.directory=None
        self.changed=False
        self.probe=None
        self.active=False
        self.ready=False
        self.reason='idle'
        self.shared_login=False

    def _prepare(self):
        runtime=Path(self.host.get('XDG_RUNTIME_DIR',''))
        if not private_dir(self.run) or not private_dir(runtime):raise ValueError('insecure session directory')
        if self.nested.get(ADDRESS)!=self.host[ADDRESS]:raise ValueError('session bus mismatch')
        way=Path(self.nested.get('WAYLAND_DISPLAY',''))
        if not way.is_absolute():raise ValueError('nested display is not absolute')
        way=way.resolve(strict=True)
        outer=runtime/self.host.get('WAYLAND_DISPLAY','')
        if not owned_socket(outer) or not owned_socket(way) or way.samefile(outer):
            raise ValueError('invalid display pair')
        # An auxiliary XWayland satellite uses its own socket and no host cookie.
        display=self.nested.get('DISPLAY','')
        if not re.fullmatch(r':[0-9]{1,6}(?:\.\d+)?',display) or display==self.host.get('DISPLAY'):
            display=''
        self.nested.pop('XAUTHORITY',None)
        self.nested.pop('DISPLAY',None)
        if display:self.nested['DISPLAY']=display
        self.nested.update(WAYLAND_DISPLAY=str(way),GDK_BACKEND='wayland',QT_QPA_PLATFORM='wayland',
                           XDG_RUNTIME_DIR=str(runtime),XDG_CURRENT_DESKTOP='Hyprland',
                           XDG_SESSION_TYPE='wayland',XDG_SESSION_DESKTOP='Tuxintosh')
        # Keep the picker path a single safe token even when the bundle or
        # application contains spaces. XDPH may invoke the command via a shell.
        safe=self.run if re.fullmatch(r'/[a-zA-Z0-9_./-]+',str(self.run)) else Path('/tmp')
        self.directory=Path(tempfile.mkdtemp(prefix='tux-xdph-',dir=safe))
        picker=self.directory/'hyprland-share-picker'
        if not os.access(HERE/'session-picker',os.X_OK):raise ValueError('missing picker wrapper')
        picker.symlink_to(HERE/'session-picker')
        cfg=self.directory/'hypr'
        cfg.mkdir(mode=0o700)
        (cfg/'xdph.conf').write_text('screencopy {\n    custom_picker_binary = '+str(picker)+'\n}\n')
        self.capture=dict(self.host,XDG_CONFIG_HOME=str(self.directory),TUX_PICKER_WAYLAND=str(way),
                          TUX_PICKER_DISPLAY=display,PATH=str(self.directory)+':/usr/bin:/bin')
        # Only the backend sees the original display and PipeWire instance.
        # The wrapper changes display for the picker, preserving source lists.
        self.ui=dict(self.nested,GTK_USE_PORTAL='0')
        for key in ('GDK_BACKEND','QT_QPA_PLATFORM'):
            if not self.host.get(key):self.host[key]='wayland'

    def _spawn(self,name):
        if name==NOTIF:
            helper=HERE/'session-notifications.py'
            if not helper.is_file():return
            proc=subprocess.Popen(['/usr/bin/python3','-I',str(helper)],env=self.ui,
                                  stdout=subprocess.DEVNULL,start_new_session=True,**SILENT)
            self.children[name]=proc
            return
        args=[BINS[name]]
        if name!=XDPH and not self.shared_login:args.append('--replace')
        proc=subprocess.Popen(args,env=self.capture if name==XDPH else self.ui,
                              stdout=subprocess.DEVNULL,start_new_session=True,**SILENT)
        self.children[name]=proc

    def start(self):
        if self.active:return True
        if not private_bus(self.host):
            self.reason='not a private Tuxintosh login'
            return False
        try:
            self._prepare()
            address = login_bus(self.host)
            self.shared_login = bool(address)
            if address:
                # Start our own UI and picker with explicit per-process display
                # variables. Do not send an environment update to the user bus.
                for env in (self.ui,self.capture,self.nested):
                    env[ADDRESS] = address
            else:
                self.changed=True
                activation(self.nested)
            self._spawn(NOTIF)
            self._spawn(XDPH)
            self._spawn(GTK)
            self.active=True
            self.ready=False
            self.reason='waiting for private backends'
            self.until=time.monotonic()+5.
            self.next_check=0.
            return True
        except (OSError,ValueError,subprocess.SubprocessError,RuntimeError) as exc:
            self.close()
            self.reason='startup failed: '+type(exc).__name__
            return False

    def tick(self):
        # A short asynchronous bus check prevents a frontend activation race.
        # Do not wait on app startup or on Xwayland in the app manager loop.
        if not self.active or self.ready:return
        now=time.monotonic()
        try:
            if self.probe is not None:
                if self.probe.poll() is None:
                    if now<self.probe_expiry:return
                    stop(self.probe)
                data=self.probe.stdout.read(65536) or b''
                self.probe.stdout.close()
                self.probe=None
                names=data.split()
                if XDPH.encode() in names and GTK.encode() in names:
                    self._spawn(FRONT)
                    self.ready=True
                    self.reason='session backends registered'
                    return
            if now>=self.until:
                # Keep successful services. The private bus can still activate
                # missing ones, and a timed-out startup gets no busy retry loop.
                self.ready=True
                self.reason='partial portal registration'
                return
            if now>=self.next_check:
                self.probe=subprocess.Popen(['/usr/bin/dbus-send','--bus='+self.nested[ADDRESS],
                  '--print-reply=literal','--reply-timeout=450','--dest=org.freedesktop.DBus',
                  '/org/freedesktop/DBus','org.freedesktop.DBus.ListNames'],
                  env=self.host,stdout=subprocess.PIPE,**SILENT)
                self.next_check=now+.25
                self.probe_expiry=now+.8
        except (OSError,subprocess.SubprocessError):
            self.ready=True
            self.reason='portal activation fallback'

    def close(self):
        self.active=False
        self.ready=False
        stop(self.probe)
        if self.probe is not None:self.probe.stdout.close()
        self.probe=None
        if self.changed and private_bus(self.host):
            try:activation(self.host)
            except (OSError,subprocess.SubprocessError):pass
        self.changed=False
        self.nested[ADDRESS]=self.host[ADDRESS]
        self.shared_login=False
        for child in reversed(tuple(self.children.values())):stop(child)
        self.children.clear()
        if self.directory:
            shutil.rmtree(self.directory,ignore_errors=True)
            self.directory=None
        self.reason='closed'
