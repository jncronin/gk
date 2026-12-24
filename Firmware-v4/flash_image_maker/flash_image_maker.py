#!/usr/bin/env python3

import sys
from elftools.elf.elffile import ELFFile
import argparse

FLASH_BASE = 0x60000000

parser = argparse.ArgumentParser("flash_image_maker")
parser.add_argument("-o", "--output-file", type=str, help="Output filename", required=True)
parser.add_argument("-s", "--output-size", type=int, help="Size of output flash file", required=False, default=4*1024*1024)
parser.add_argument("input_files", nargs="+")
args = parser.parse_args()

flash_buffer = bytearray(args.output_size)

for ifile in args.input_files:
    with open(ifile, "rb") as f:
        elffile = ELFFile(f)

        if elffile['e_type'] == 'ET_EXEC':
            for segment in elffile.iter_segments():
                if segment['p_type'] == 'PT_LOAD' and segment['p_filesz'] > 0:
                    data = segment.data()
                    paddr = segment['p_paddr']
                    flash_offset = paddr - FLASH_BASE

                    if flash_offset < 0 or (flash_offset + len(data)) > args.output_size:
                        print(f"Segment outside flash: {hex(paddr)} - {hex(paddr + len(data))}")
                        sys.exit(1)
                    
                    flash_buffer[flash_offset:flash_offset + len(data)] = data

                    print(f"{str(ifile)}: PT_LOAD: {hex(paddr)} - {hex(paddr + len(data))}")
                    
        if elffile['e_type'] == 'ET_REL':
            for section in elffile.iter_sections():
                if section['sh_type'] == 'SHT_PROGBITS' and section['sh_size'] > 0:
                    data = section.data()
                    paddr = section['sh_addr']

                    flash_offset = paddr - FLASH_BASE

                    if flash_offset < 0 or (flash_offset + len(data)) > args.output_size:
                        print(f"Section outside flash: {hex(paddr)} - {hex(paddr + len(data))}")
                        sys.exit(1)
                    
                    flash_buffer[flash_offset:flash_offset + len(data)] = data

                    print(f"{str(ifile)}: SHT_PROGBITS: {hex(paddr)} - {hex(paddr + len(data))}")

with open(args.output_file, "wb") as f:
    f.write(flash_buffer)

# e.g. python3 .\flash_image_maker.py -o test.img ..\ssbl-a\build\gkv4_ssbl_a.elf ..\gkos\build\gkos.bin.elf ..\secure_monitor\build\gkos_sm.bin.elf ..\cm33-firmware\build\gkv4_cm33.elf

# net setup:
# sudo ip tuntap add dev tap0 mode tap user $USER
# sudo ip addr add 192.168.100.1/24 dev tap0
# sudo ip link set dev tap0 up

# run with: ./build/qemu-system-aarch64 -machine gk,cm33_proxy=on -kernel ~/jncro/source/repos/gk/Firmware-v4/fsbl-a/build/gkv4_fsbl_a.elf -m 1G -pflash ~/jncro/source/repos/gk/Firmware-v4/flash_image_maker/test.img -drive id=sd0,file=$HOME/sd.qcow2,format=qcow2,if=none -device virtio-blk-device,drive=sd0 -netdev tap,id=net0,ifname=tap0,script=no,downscript=no -device virtio-net-device,netdev=net0 -monitor stdio -s

# for net packet dump: -object filter-dump,id=net0,netdev=net0,file=dump.pcap

# for actual cm33 - remove ,cm33_proxy=on (leave proxy on for better debugging)

# for profiling with github.com/qualcomm/qemu-profiler: -plugin ~/qemu-profiler/target/release/libtcg_prof_6.so,tier=calls,output=profile.pgo

# for cgsort hot edges:
#  target/release/tcg-prof-convert cgsort --input ~/src/qemu/profile.pgo -b ~/src/gk-repo/22_doom/chocolatedoom/build-gkrepo/src/chocolate-doom -o cgsort-doom.txt

# for call graphs:
#  target/release/tcg-prof-convert autofdo --input ~/src/qemu/profile.pgo -b ~/src/gk-repo/22_doom/chocolatedoom/build-gkrepo/src/chocolate-doom -o autofdo-doom.txt
#  llvm-profgen --unsymbolized-profile=autofdo-doom.txt --binary=/home/jncronin/src/gk-repo/22_doom/chocolatedoom/build-gkrepo/src/chocolate-doom --format=text -o prof-doom.txt

# for mounting qcow2
# sudo modprobe nbd max_part=8
#  sudo qemu-nbd --connect=/dev/nbd0 ~/sd.qcow2 && sleep 0.2 && sudo mount -t vfat /dev/nbd0p1 /mnt/d && sudo cp gksshd-0.1.1-gk.tar.gz /mnt/d && sudo umount /mnt/d && sudo qemu-nbd --disconnect /dev/nbd0 