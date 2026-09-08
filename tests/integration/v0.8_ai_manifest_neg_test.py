import subprocess
import os
import sys

from ai_service_test import FAT_IMG
from ai_service_test import ISO, INIT_ELF, SVC_ELF, SERIAL_LOG, _rm, Bridge, handshake, Session, OP_PROJ_DETECT, OP_PROJ_DEPS, OP_FS_READ, E_NOENT, a_path, a_u64

BRIDGE_PORT = 45574

def main():
    for p in (SERIAL_LOG, FAT_IMG):
        _rm(p)

    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16', '--scratch'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', INIT_ELF, '::/INIT.ELF'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', SVC_ELF, '::/AI_SVC.ELF'], check=True)

    qemu = subprocess.Popen(
        ['qemu-system-x86_64', '-cdrom', ISO, '-boot', 'd', '-drive', 'file=%s,if=ide,index=0,format=raw' % FAT_IMG, '-serial', 'file:%s' % SERIAL_LOG, '-chardev', 'socket,id=aibr,host=127.0.0.1,port=%d,server=on,wait=off' % BRIDGE_PORT, '-serial', 'chardev:aibr', '-accel', 'tcg', '-display', 'none', '-no-reboot', '-no-shutdown', '-m', '256M'],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )

    br = Bridge(BRIDGE_PORT)
    schema_id, tools = handshake(br, [])
    s = Session(br, tools)

    det = s.call('project.detect missing', OP_PROJ_DETECT, [], want_err=E_NOENT)
    if 'no /SUTRA.PRJ' not in det['out']:
        print('FAIL: project.detect out: ' + det['out'])
        sys.exit(1)

    dep = s.call('project.deps missing', OP_PROJ_DEPS, [], want_err=E_NOENT)
    if 'no /SUTRA.PRJ' not in dep['out']:
        print('FAIL: project.deps out: ' + dep['out'])
        sys.exit(1)
        
    rd = s.call('fs.read missing', OP_FS_READ, [a_path('/NOPE.TXT'), a_u64(64)], want_err=E_NOENT)

    br.close()
    qemu.terminate()
    print('PASS: missing manifest and missing files correctly yield NOENT')
    sys.exit(0)

if __name__ == '__main__':
    main()
