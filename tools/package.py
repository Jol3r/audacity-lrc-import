"""Build a portable Windows installer ZIP and a manual-install MEXT. Python 3.9+."""
import hashlib
import json
from pathlib import Path
from zipfile import ZipFile, ZIP_DEFLATED

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'dist'
DLL = 'platform/windows/x86_64/lrc_import.dll'
RUNTIME = ['manifest.json', 'main.js', 'lrc.js', DLL]
EXTRAS = ['LICENSE', 'README.md', 'examples/sample.lrc',
          'docs/shortcuts-binding-example.xml', 'tools/Start-AudacityLrc.ps1']


def digest(data):
    return hashlib.sha256(data).hexdigest()


def archive(path, files, prefix=''):
    with ZipFile(path, 'w', ZIP_DEFLATED, compresslevel=9) as z:
        for name, data in files.items():
            z.writestr(prefix + name, data)
    with ZipFile(path) as z:
        assert not z.testzip()
        assert {n: z.read(prefix + n) for n in files} == files
    print(digest(path.read_bytes()), path.name)


def main():
    if not (ROOT / DLL).is_file():
        raise SystemExit('Missing lrc_import.dll. Run build.cmd first.')
    files = {n: (ROOT / n).read_bytes() for n in RUNTIME + EXTRAS}
    version = json.loads(files['manifest.json'])['version']
    name = f'audacity-lrc-import-{version}-win64'
    native = files[DLL]
    if (not native.startswith(b'MZ') or b'lrc_test_' in native
            or any(x not in native for x in (b'extension_dispatch_v0', b'ModuleDispatch', b'GetVersionString'))):
        raise SystemExit('Expected the release DLL without test hooks.')
    OUT.mkdir(exist_ok=True)
    archive(OUT / (name + '.mext'), files)
    files['SHA256SUMS.txt'] = ''.join(
        f'{digest(files[n])}  {n}\n' for n in RUNTIME
    ).encode('ascii')
    for n in ('Install.ps1', 'Install.cmd'):
        content = (ROOT / n).read_bytes()
        if n.endswith('.ps1') and not content.startswith(b'\xef\xbb\xbf'):
            raise SystemExit('Install.ps1 needs UTF-8 BOM for Windows PowerShell 5.1.')
        files[n] = content.replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
    archive(OUT / (name + '-installer.zip'), files, name + '/')


if __name__ == '__main__':
    main()
