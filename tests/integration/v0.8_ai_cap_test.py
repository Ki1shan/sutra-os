#!/usr/bin/env python3
import sys
import subprocess
import time
import re

def fail(msg):
    print("FAIL: " + msg)
    return 1

def main():
    print("=== v0.8 Phase 7: H9 AI-service capability boundary test ===")
    
    FAT_IMG = '/tmp/fat_v08_ai_cap.img'
    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16', '--scratch'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', 'user/ai_init.elf', '::/INIT.ELF'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', 'user/ai_svc.elf', '::/AI_SVC.ELF'], check=True)
    
    qemu = subprocess.Popen(
        ['qemu-system-x86_64', '-cdrom', 'build/buddy-os.iso', '-boot', 'd',
         '-drive', 'file=' + FAT_IMG + ',format=raw,if=ide',
         '-smp', '1', '-m', '256M', '-display', 'none', '-serial', 'file:cap_test.log'],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
    )
    
    serial = ''
    try:
        # Give it a few seconds to boot and hit the _start of /AI_SVC.ELF
        out, _ = qemu.communicate(timeout=15.0)
        with open('cap_test.log', 'r') as f: serial = f.read()
    except subprocess.TimeoutExpired:
        qemu.terminate()
        try:
            out, _ = qemu.communicate(timeout=2.0)
            with open('cap_test.log', 'r') as f: serial = f.read()
        except subprocess.TimeoutExpired:
            qemu.kill()
            out, _ = qemu.communicate()
            with open('cap_test.log', 'r') as f: serial = f.read()

    if '[ai-svc] SUTRA AI Service up' not in serial:
        print("Serial output was:")
        print(serial)
        return fail('AI service did not boot / print startup message')
        
    # The crucial criteria: kernel audit deny log AND userspace verification message
    expected_audit = r'\[audit\] deny pid=\d+ sys=6 need=0x0000000000000100 have=0x00000000000000ff'
    if not re.search(expected_audit, serial):
        print("Serial output was:")
        print(serial)
        return fail('No matching [audit] deny marker for the SYS_READ_EVENT refusal by AI service')
        
    if '[ai-svc] CAP_INPUT boundary verified (sys_read_event denied)' not in serial:
        return fail('AI service did not report that sys_read_event was denied')
        
    print("PASS: AI service boundary strictly enforced. Service lacks CAP_INPUT and kernel correctly blocked and audited its attempt to read input events.")
    return 0

if __name__ == '__main__':
    sys.exit(main())
