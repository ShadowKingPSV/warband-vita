#!/usr/bin/env python3
"""prepare_mod.py and send_mod.py step by step, for the Windows package (windows/make_zip.py).

Usage: python3 tools/mods/wizard.py [mod archive, installer or module.ini] [OBB file or zip with the OBBs]

Asks for the files, unpacks the mod (7-Zip), prepares it and sends it to the Vita. Works in the folder
$WBMOD_HOME (default: the current one): work/ holds the game's files, "For the Vita"/ the prepared mods.
"""
import os
import queue
import re
import shutil
import socket
import subprocess
import sys
import threading
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gamefiles    # noqa: E402
import known        # noqa: E402
import send_mod     # noqa: E402

WIN = os.name == 'nt'
HOME = os.path.abspath(os.environ.get('WBMOD_HOME') or os.getcwd())
WORK, OUT = os.path.join(HOME, 'work'), os.path.join(HOME, 'For the Vita')
GAME, MOD, OBB = os.path.join(WORK, 'game'), os.path.join(WORK, 'mod'), os.path.join(WORK, 'obb')
IPFILE, LOG = os.path.join(WORK, 'ip.txt'), os.path.join(WORK, 'log.txt')
ARCHIVES = ('.7z', '.rar', '.zip', '.exe')

TEXT = {
    'hello': ('Warband Vita mod tool\nIt prepares a PC mod for the Vita. Your files are only read, never changed.',
              'Warband Vita mod aracı\nBir PC modunu Vita\'ya hazırlar. Dosyalarınız yalnız okunur, değiştirilmez.'),
    'what': ('What do you want to do?', 'Ne yapmak istiyorsunuz?'),
    'new': ('Prepare a mod', 'Yeni bir mod hazırla'),
    'send_old': ('Send to the Vita: %s', 'Vita\'ya gönder: %s'),
    'number': ('Type a number and press Enter: ', 'Numarayı yazıp Enter\'a basın: '),
    'dialog': ('A window opens now. If you do not see it, look behind this one.',
               'Şimdi bir pencere açılacak. Görmüyorsanız bu pencerenin arkasına bakın.'),
    'path': ('Type the full path of the file (or drag the file here) and press Enter: ',
             'Dosyanın tam yolunu yazın (ya da dosyayı buraya sürükleyin) ve Enter\'a basın: '),
    'none': ('No file chosen.', 'Dosya seçilmedi.'),
    'nofile': ('There is no such file: %s', 'Böyle bir dosya yok: %s'),
    'game': ('GAME FILES (only the first time)\nChoose main.40.com.taleworlds.mbwarband.obb. The patch.60... file must be in '
             'the same folder.\nIf your files are in a zip, choose the zip.',
             'OYUN DOSYALARI (yalnız ilk seferde)\nmain.40.com.taleworlds.mbwarband.obb dosyasını seçin. patch.60... dosyası '
             'aynı klasörde olmalı.\nDosyalarınız zip içindeyse zip\'i seçin.'),
    'game_title': ('Choose main.40...obb (or the zip that holds it)', 'main.40...obb dosyasını (ya da içinde olduğu zip\'i) seçin'),
    'game_bad': ('These are not the game files the port needs: %s', 'Bunlar portun istediği oyun dosyaları değil: %s'),
    'no_obb': ('main.40...obb and patch.60...obb are not both there', 'main.40...obb ve patch.60...obb birlikte bulunamadı'),
    'game_ok': ('Game files are ready.', 'Oyun dosyaları hazır.'),
    'mod': ('THE MOD\nChoose the file you downloaded (.7z, .rar, .zip or .exe). It is opened, not installed.\n'
            'If the mod is already unpacked, choose the module.ini in its folder.',
            'MOD\nİndirdiğiniz dosyayı seçin (.7z, .rar, .zip ya da .exe). Dosya kurulmaz, yalnız içi açılır.\n'
            'Mod zaten bir klasöre açılmışsa o klasördeki module.ini dosyasını seçin.'),
    'mod_title': ('Choose the mod file', 'Mod dosyasını seçin'),
    'unpack': ('Unpacking %s ...', '%s açılıyor...'),
    'cannot': ('This file cannot be opened. Install or unpack the mod yourself, then choose the module.ini in its folder.',
               'Bu dosya açılamadı. Modu kendiniz kurun ya da açın, sonra klasöründeki module.ini dosyasını seçin.'),
    'no_ini': ('There is no Warband module in this file (no module.ini).', 'Bu dosyanın içinde Warband modülü yok (module.ini bulunamadı).'),
    'which': ('The file holds more than one module. Which one?', 'Dosyada birden çok modül var. Hangisi?'),
    'tried': ('This mod was tried on a Vita: %s', 'Bu mod Vita\'da denendi: %s'),
    'untried': ('This mod (or this version) was not tried. It may not work.', 'Bu mod (ya da bu sürümü) denenmedi. Çalışmayabilir.'),
    'lang': ('A translation of this mod is added: %s', 'Bu modun çevirisi ekleniyor: %s'),
    'name': ('Name on the Vita (Enter = %s): ', 'Vita\'daki adı (Enter = %s): '),
    'name_bad': ('Only A-Z, digits, space, _ - and . can be used.', 'Yalnız İngilizce harf, rakam, boşluk, _ - ve . kullanılabilir.'),
    'again': ('%s is there already. Prepare it again?', '%s zaten hazır. Yeniden hazırlansın mı?'),
    'yes': ('Yes', 'Evet'), 'no': ('No', 'Hayır'),
    'space': ('Only %d GB free on this disk, about 6 GB are needed. Go on?',
              'Bu diskte %d GB boş yer var, yaklaşık 6 GB gerekiyor. Devam edilsin mi?'),
    'wait': ('Preparing. This takes 2 to 15 minutes, on a slow computer longer. Do not close this window.',
             'Hazırlanıyor. 2-15 dakika sürer, yavaş bilgisayarda daha uzun. Bu pencereyi kapatmayın.'),
    'failed': ('The mod could not be prepared. The messages are in %s', 'Mod hazırlanamadı. Mesajlar şu dosyada: %s'),
    'ready': ('READY: %s', 'HAZIR: %s'),
    'missing': ('%s commands of this mod do not exist on the Vita, features that use them will not work. Details: REPORT.md',
                'Bu modun %s komutu Vita\'da yok, bunları kullanan özellikler çalışmaz. Ayrıntı: REPORT.md'),
    'wse': ('This mod mentions WSE. If it needs WSE, it will not work.', 'Bu modda WSE adı geçiyor. WSE istiyorsa çalışmaz.'),
    'send': ('SEND TO THE VITA\nThe mod takes %d MB on the Vita\'s memory card. Keep another 350 MB free for the game.\n'
             '1. Close the game. 2. Open VitaShell and press SELECT. 3. Type the address it shows here.\n'
             'To copy the folder yourself, just press Enter.',
             'VITA\'YA GÖNDER\nMod, Vita\'nın hafıza kartında %d MB yer kaplar. Oyun için 350 MB daha boş yer bırakın.\n'
             '1. Oyunu kapatın. 2. VitaShell\'i açıp SELECT\'e basın. 3. Ekrandaki adresi buraya yazın.\n'
             'Klasörü kendiniz kopyalayacaksanız yalnız Enter\'a basın.'),
    'ip': ('Address: ', 'Adres: '),
    'ip_old': ('Address (type + for %s, the last one): ', 'Adres (son kullanılan %s için + yazın): '),
    'ip_bad': ('That is not an address like 192.168.1.20', 'Bu 192.168.1.20 gibi bir adres değil'),
    'ip_no': ('The Vita does not answer at %s. Is VitaShell open, SELECT pressed and the same Wi-Fi in use?',
              '%s adresindeki Vita cevap vermiyor. VitaShell açık mı, SELECT\'e bastınız mı, aynı Wi-Fi\'da mısınız?'),
    'sent': ('Done. Start the game and choose %s on the first screen.', 'Bitti. Oyunu açın ve ilk ekranda %s modunu seçin.'),
    'notsent': ('The transfer did not finish. Start the tool again and choose "Send to the Vita", it goes on from there.',
                'Aktarım bitmedi. Aracı yeniden açıp "Vita\'ya gönder"i seçin, kaldığı yerden devam eder.'),
    'nogame': ('The game\'s folder (ux0:data/warband) is not on this Vita. Install the game and start it once, then send the '
               'mod again.',
               'Bu Vita\'da oyunun klasörü (ux0:data/warband) yok. Önce oyunu kurup bir kez açın, sonra modu yeniden '
               'gönderin.'),
    'noroom': ('The Vita did not take all files. Its memory card is probably full: this mod takes %d MB. Make room, start the '
               'tool again and choose "Send to the Vita", it goes on from there.',
               'Vita bütün dosyaları almadı. Hafıza kartı büyük olasılıkla dolu: bu mod %d MB yer kaplar. Yer açın, aracı '
               'yeniden açıp "Vita\'ya gönder"i seçin, kaldığı yerden devam eder.'),
    'copy': ('Copy the folder "%s" to\n  ux0:data/warband/patch/Modules/\non the Vita. Then start the game and choose it on the first '
             'screen.\nDo not share this folder: it holds pieces of your game files.',
             '"%s" klasörünü Vita\'da şuraya kopyalayın:\n  ux0:data/warband/patch/Modules/\nSonra oyunu açın ve ilk ekranda modu '
             'seçin.\nBu klasörü paylaşmayın, içinde oyun dosyalarınızdan parçalar var.'),
    'long': ('The path of this folder is long. If something fails, move the tool to a short one like C:\\WarbandMods',
             'Bu klasörün yolu uzun. Hata çıkarsa aracı C:\\WarbandMods gibi kısa bir yere taşıyın.'),
}


def turkish():
    if WIN:
        import ctypes
        return ctypes.windll.kernel32.GetUserDefaultUILanguage() & 0x3FF == 0x1F
    return os.environ.get('LANG', '').startswith('tr')


TR = turkish()


def T(key, *a):
    s = TEXT[key][TR]
    return s % a if a else s


def say(key, *a):
    print('\n' + T(key, *a), flush=True)


class Stop(Exception):
    """A message for the player; the tool ends."""


def choose(title, options):
    """Index of the chosen line"""
    print('\n' + title)
    for i, o in enumerate(options, 1):
        print('  %d. %s' % (i, o))
    while True:
        a = input(T('number')).strip()
        if a.isdigit() and 1 <= int(a) <= len(options):
            return int(a) - 1


def dialog(title, patterns):
    """The Windows "open file" window. Returns a path, '' when it was closed, None when there is no window."""
    import ctypes
    from ctypes import wintypes as w

    class OFN(ctypes.Structure):
        _fields_ = [('size', w.DWORD), ('owner', w.HWND), ('inst', w.HINSTANCE), ('filter', ctypes.c_void_p),
                    ('cfilter', ctypes.c_void_p), ('ncfilter', w.DWORD), ('ifilter', w.DWORD),
                    ('file', ctypes.c_void_p), ('nfile', w.DWORD), ('ftitle', ctypes.c_void_p), ('nftitle', w.DWORD),
                    ('dir', w.LPCWSTR), ('title', w.LPCWSTR), ('flags', w.DWORD), ('foff', w.WORD), ('fext', w.WORD),
                    ('ext', w.LPCWSTR), ('data', w.LPARAM), ('hook', ctypes.c_void_p), ('templ', w.LPCWSTR),
                    ('res', ctypes.c_void_p), ('dres', w.DWORD), ('flagsex', w.DWORD)]
    text = '%s\0%s\0\0' % (patterns, patterns)
    filt = (ctypes.c_wchar * len(text))(*text)
    buf = ctypes.create_unicode_buffer(4096)
    o = OFN(size=ctypes.sizeof(OFN), filter=ctypes.addressof(filt), ifilter=1, file=ctypes.addressof(buf), nfile=4096,
            title=title, flags=0x80000 | 0x1000 | 0x8 | 0x4)     # explorer, must exist, keep the folder, no read-only box
    dll = ctypes.WinDLL('comdlg32')
    if dll.GetOpenFileNameW(ctypes.byref(o)):
        return buf.value
    return None if dll.CommDlgExtendedError() else ''


def ask_file(title, patterns, given):
    if given:
        path = given.pop(0)
    else:
        path = None
        if WIN:
            print(T('dialog'), flush=True)
            try:
                path = dialog(title, patterns)
            except (OSError, AttributeError):
                path = None
        if path is None:
            path = input(T('path'))
    path = path.strip().strip('"\'')
    if not path:
        raise Stop(T('none'))
    if not os.path.isfile(path):
        raise Stop(T('nofile', path))
    return os.path.abspath(path)


def clear(folder):
    """Only for folders this tool makes itself, inside work/ and "For the Vita"/"""
    if os.path.commonpath([os.path.abspath(folder), HOME]) != HOME or os.path.abspath(folder) in (HOME, WORK, OUT):
        raise ValueError(folder)
    if os.path.isdir(folder):
        def again(func, p, _):          # read-only files of an archive cannot be deleted on Windows
            os.chmod(p, 0o700)
            func(p)
        shutil.rmtree(folder, onerror=again)


def game_files(given):
    if all(gamefiles.have(GAME, s) for s in ('main', 'patch')):
        return
    say('game')
    path = ask_file(T('game_title'), '*.obb;*.zip', given)
    os.makedirs(GAME, exist_ok=True)
    folder = os.path.dirname(path)
    try:
        if path.lower().endswith('.zip'):
            folder = OBB
            clear(OBB)
            os.makedirs(OBB)
            with zipfile.ZipFile(path) as z:
                for i in z.infolist():
                    n = i.filename.replace('\\', '/').rsplit('/', 1)[-1]
                    if re.fullmatch(r'(main|patch)\.[\w.]+\.obb', n, re.I):
                        print('  ' + n, flush=True)
                        with z.open(i) as a, open(os.path.join(OBB, n), 'wb') as b:
                            shutil.copyfileobj(a, b, 1 << 20)
        for slot in ('main', 'patch'):
            if gamefiles.have(GAME, slot):
                continue
            obb = gamefiles.find_obb(folder, slot)
            if not obb:
                raise ValueError(T('no_obb'))
            print('  ' + os.path.basename(obb), flush=True)
            clear(os.path.join(GAME, slot))
            gamefiles.extract(obb, os.path.join(GAME, slot))
            if not gamefiles.have(GAME, slot):
                raise ValueError(os.path.basename(obb))
    except (ValueError, zipfile.BadZipFile) as e:
        raise Stop(T('game_bad', e))
    finally:
        clear(OBB)
    print(T('game_ok'))


def unpack(path, to):
    say('unpack', os.path.basename(path))
    r = subprocess.run(['7z', 'x', '-y', '-bso0', '-bsp0', '-p-', '-o' + to, path], stdin=subprocess.DEVNULL,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return r.returncode in (0, 1)        # 1: warnings only


def modules(folder):
    """Folders with a module.ini, not looking inside a module"""
    found = []
    for d, ds, fs in os.walk(folder):
        ds[:] = sorted(x for x in ds if x != '$PLUGINSDIR')
        if any(f.lower() == 'module.ini' for f in fs):
            found.append(d)
            ds[:] = []
    return found


def mod_folder(given):
    """(module folder, a name to start from)"""
    say('mod')
    path = ask_file(T('mod_title'), '*.7z;*.rar;*.zip;*.exe;module.ini', given)
    if os.path.basename(path).lower() == 'module.ini':
        return os.path.dirname(path), os.path.basename(os.path.dirname(path))
    if not path.lower().endswith(ARCHIVES):
        raise Stop(T('cannot'))
    clear(MOD)
    if not unpack(path, MOD):
        raise Stop(T('cannot'))
    found = modules(MOD)
    if not found:                       # an archive in the archive
        inner = [os.path.join(d, f) for d, _, fs in os.walk(MOD) for f in fs if f.lower().endswith(ARCHIVES)]
        for i, p in enumerate(sorted(inner, key=os.path.getsize, reverse=True)[:3]):
            if unpack(p, os.path.join(MOD, 'inner%d' % i)):
                found += modules(os.path.join(MOD, 'inner%d' % i))
    if not found:                       # 7-Zip opens any .exe, a setup program it does not know as code sections
        exe = any(f.lower().endswith('.exe') for _, _, fs in os.walk(MOD) for f in fs)
        raise Stop(T('cannot' if exe or path.lower().endswith('.exe') else 'no_ini'))
    src = found[0] if len(found) == 1 else found[choose(T('which'), [os.path.relpath(f, MOD) for f in found])]
    base = os.path.basename(src)
    return src, os.path.splitext(os.path.basename(path))[0] if src == MOD or re.fullmatch(r'inner\d', base) else base


def mod_name(src, start):
    name = known.find(src)[0]
    if name:
        say('tried', name)
        return name
    say('untried')
    start = re.sub(r'(-\d+){2,}$', '', start)         # Nexus: name-mod number-version
    flat = start.translate(str.maketrans('ığüşöçİĞÜŞÖÇ', 'igusocIGUSOC'))
    flat = re.sub(r'\s+', ' ', re.sub(r'[^A-Za-z0-9 _.-]', '', flat)).strip(' .-_')[:40].rstrip(' .') or 'Mod'
    if flat.lower() == 'native':
        flat = 'Mod'
    while True:
        a = input(T('name', flat)).strip() or flat
        if re.fullmatch(r'[A-Za-z0-9_-][A-Za-z0-9 _.-]{0,39}', a) and not a.endswith('.') and a.lower() != 'native':
            return a
        print(T('name_bad'))


def run(script, *args):
    """A script of this folder; its lines go to the screen and to work/log.txt, the time runs along."""
    p = subprocess.Popen([sys.executable, '-I', '-X', 'utf8', '-u', os.path.join(HERE, script)] + list(args),
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, encoding='utf-8',
                         errors='replace')
    q, t0, tty = queue.Queue(), time.time(), sys.stdout.isatty()

    def read():
        for ln in p.stdout:
            q.put(ln)
        q.put(None)
    threading.Thread(target=read, daemon=True).start()
    with open(LOG, 'a', encoding='utf-8') as log:
        log.write('\n%s %s %s\n' % (time.strftime('%Y-%m-%d %H:%M'), script, ' '.join(args)))
        while True:
            try:
                ln = q.get(timeout=1)
            except queue.Empty:
                if tty:
                    t = int(time.time() - t0)
                    print('\r  %d:%02d ' % (t // 60, t % 60), end='', flush=True)
                continue
            if ln is None:
                break
            print(('\r' if tty else '') + ln.rstrip('\n'), flush=True)
            log.write(ln)
            log.flush()
    if tty:
        print('\r        \r', end='')
    return p.wait()


def translations(src):
    """--lang options for translations/<known name>/<language>/*.csv next to Start.bat"""
    root, opts = os.path.join(HOME, 'translations', known.find(src)[0] or '-'), []
    for lang in sorted(os.listdir(root)) if os.path.isdir(root) else []:
        say('lang', lang)
        opts += ['--lang', '%s=%s' % (lang, os.path.join(root, lang))]
    return opts


def prepare(given):
    free = shutil.disk_usage(HOME).free >> 30
    if free < 6 and choose(T('space', free), [T('yes'), T('no')]):
        raise Stop('')
    game_files(given['obb'])
    src, start = mod_folder(given['mod'])
    name = mod_name(src, start)
    out = os.path.join(OUT, name)
    if os.path.isdir(out) and not os.path.isfile(os.path.join(out, 'REPORT.md')):
        clear(out)                      # the window was closed before it was ready: the report comes last
    if os.path.isdir(out):
        if choose(T('again', name), [T('yes'), T('no')]):
            return name
        clear(out)
    say('wait')
    if run('prepare_mod.py', src, out, '--game', GAME, *translations(src)):
        clear(out)
        raise Stop(T('failed', LOG))
    clear(MOD)
    say('ready', out)
    with open(os.path.join(out, 'REPORT.md'), encoding='utf-8') as f:
        report = f.read()
    m = re.search(r'\| Missing operations \| (\d+) \|', report)
    if m and m[1] != '0':
        print(T('missing', m[1]))
    if 'the mod mentions WSE' in report and not known.find(out)[0]:
        print(T('wse'))
    return name


def send(name):
    out, old = os.path.join(OUT, name), ''
    if os.path.isfile(IPFILE):
        with open(IPFILE, encoding='ascii', errors='replace') as f:
            old = f.read().strip()
    size = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(out) for f in fs) >> 20
    say('send', size)
    while True:
        a = input(T('ip_old', old) if old else T('ip')).strip()
        if old and a == '+':
            a = old
        if not a:
            say('copy', out)
            if WIN:
                try:
                    os.startfile(OUT)
                except OSError:
                    pass
            return
        m = re.search(r'(?<![\d.])(\d{1,3}(?:\.\d{1,3}){3})(?![\d.])', a)
        if not m or any(int(x) > 255 for x in m[1].split('.')):
            print(T('ip_bad'))
            continue
        try:
            socket.create_connection((m[1], 1337), 6).close()
        except OSError:
            print(T('ip_no', m[1]))
            continue
        break
    with open(IPFILE, 'w', encoding='ascii') as f:
        f.write(m[1])
    r = run('send_mod.py', m[1], out)
    if r == 0:
        say('sent', name)
    elif r == send_mod.NO_GAME:
        say('nogame')
    elif r == send_mod.NO_ROOM:
        say('noroom', size)
    else:
        say('notsent')


def main(argv):
    given = {'mod': [], 'obb': []}
    for a in argv:
        given['obb' if a.lower().endswith('.obb') or 'com.taleworlds.mbwarband' in os.path.basename(a).lower()
              else 'mod'].append(a)
    for d in (WORK, OUT):
        os.makedirs(d, exist_ok=True)
    print(T('hello'))
    if WIN and len(HOME) > 90:
        say('long')
    done = sorted(x for x in os.listdir(OUT) if os.path.isfile(os.path.join(OUT, x, 'REPORT.md')))
    name = None
    if done and not argv:
        i = choose(T('what'), [T('new')] + [T('send_old', x) for x in done])
        name = done[i - 1] if i else None
    send(name or prepare(given))
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv[1:]))
    except Stop as e:
        print('\n%s' % e)
        sys.exit(1)
    except (KeyboardInterrupt, EOFError):
        print()
        sys.exit(1)
