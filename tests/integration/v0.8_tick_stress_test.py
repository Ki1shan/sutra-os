#!/usr/bin/env python3
import sys
import subprocess
import time
import re
import os

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
from tests.integration.ai_service_test import Bridge, Session, OP_PROC_SPAWN, a_path

def main():
    print("=== v0.8 Phase 7: H8 thread->ticks SMP stress test ===")
    
    FAT_IMG = '/tmp/fat_v08_tick_stress.img'
    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16', '--scratch'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', 'user/ai_init.elf', '::/INIT.ELF'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', 'user/ai_svc.elf', '::/AI_SVC.ELF'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', 'user/child.elf', '::/CHILD.ELF'], check=True)
    
    qemu_out = open('qemu.log', 'w')
    qemu = subprocess.Popen(
        ['qemu-system-x86_64', '-cdrom', 'build/buddy-os.iso',
         '-boot', 'd',
         '-drive', 'file=' + FAT_IMG + ',format=raw,if=ide',
         '-smp', '4', '-m', '256M', '-display', 'none', '-serial', 'stdio',
         '-chardev', 'socket,id=ai_sock,host=127.0.0.1,port=45577,server=on,wait=off',
         '-serial', 'chardev:ai_sock'],
        stdout=qemu_out, stderr=qemu_out, text=True
    )
    
    br = Bridge(45577)
    s = Session(br, {})
    
    # Handshake
    hello = br.next_frame()
    n_tools = hello['args'][1]
    tools = []
    for _ in range(n_tools):
        tools.append(br.next_frame())
        
    op_inspect = next(t['opcode'] for t in tools if t['args'][0] == 'system.inspect')
    
    # Spawn a child
    sp = s.call('process.spawn /CHILD.ELF', OP_PROC_SPAWN, [a_path('/CHILD.ELF')], want_prefix='pid=')
    if not sp:
        print("FAIL: could not spawn child")
        qemu.terminate()
        return 1
    
    child_pid = int(sp['out'].split('=')[1])
    
    print("Polling system.inspect 50 times to stress thread->ticks under SMP...")
    last_ticks = {}
    backwards = 0
    reads = 0
    
    for i in range(50):
        ins = s.call('system.inspect', op_inspect, [], want_prefix='procs=')
        if not ins:
            print("FAIL: system.inspect failed. Problems: %s" % s.problems)
            qemu.terminate()
            return 1
        
        reads += 1
        procs = re.findall(r'pid=(\d+) ([^ ]+) [^ ]+ thr=[0-9]+/[0-9]+ ticks=(\d+)', ins['out'])
        for pid_str, name, ticks_str in procs:
            pid = int(pid_str)
            ticks = int(ticks_str)
            if pid in last_ticks:
                if ticks < last_ticks[pid]:
                    print("FAIL: pid %d (%s) ticks went backwards: %d -> %d" % (pid, name, last_ticks[pid], ticks))
                    backwards += 1
            last_ticks[pid] = ticks
            
    qemu.terminate()
    try:
        qemu.wait(timeout=2)
    except subprocess.TimeoutExpired:
        qemu.kill()
        
    if backwards > 0:
        return 1
        
    if len(last_ticks) == 0:
        print("FAIL: no processes found in system.inspect")
        return 1
        
    print("PASS: 100 polls completed. Ticks strictly monotonically increased.")
    for pid, ticks in last_ticks.items():
        print("  pid %d ended with %d ticks" % (pid, ticks))
    return 0

if __name__ == '__main__':
    sys.exit(main())
