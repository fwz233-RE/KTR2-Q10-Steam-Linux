#!/usr/bin/env python3
"""Comprehensive host-only audit of the fixed Q10 6+128/8+256 Steam Linux package (20261206)."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET

ROOT = Path('/mnt/d/Bin-Download/KTR2')
TAG = '20261206'
OUT = ROOT / f'linux-port/out/q10-6g128-steam-linux-{TAG}'
REPO = ROOT / 'linux-port'
SP_FLASH = ROOT / 'SP_Flash'
KVER = '6.1.25-android14-11-maybe-dirty'


def require(ok: bool, msg: str) -> None:
    if not ok:
        raise AssertionError(msg)


def debugfs_stat(img: Path, path: str) -> str:
    return subprocess.check_output(['/usr/sbin/debugfs', '-R', f'stat {path}', str(img)],
                                   stderr=subprocess.DEVNULL, text=True)


def debugfs_cat(img: Path, path: str) -> bytes:
    return subprocess.check_output(['/usr/sbin/debugfs', '-R', f'cat {path}', str(img)],
                                   stderr=subprocess.DEVNULL)


def main() -> None:
    img = Path(os.environ.get('KTR2_RAW_IMG', str(OUT / 'rootfs.ext4')))
    simg = OUT / 'userdata-q10-6g128.simg'
    boot_img = OUT / 'boot-candidate/boot_a.candidate.img'
    init_img = OUT / 'boot-candidate/init_boot_a.candidate.img'

    # 1. Sizes
    require(img.stat().st_size == 17179869184, 'rootfs.ext4 is not 16 GiB')
    require(boot_img.stat().st_size == 67108864, 'boot_a is not 64 MiB')
    require(init_img.stat().st_size == 8388608, 'init_boot_a is not 8 MiB')
    require(simg.is_file() and simg.stat().st_size > 100 * 1024 * 1024, 'sparse image missing or too small')

    # Verify Android sparse header expands to exact 16 GiB
    hdr = simg.open('rb').read(28)
    magic, major, minor, hdr_sz, chunk_hdr_sz, blk_sz, total_blks, total_chunks, crc = struct.unpack('<IHHHHIIII', hdr)
    require(magic == 0xED26FF3A, f'Invalid sparse magic: {magic:#x}')
    require(blk_sz * total_blks == 17179869184, f'Sparse expanded size mismatch: {blk_sz * total_blks}')
    print(f'[OK] Sparse header valid: {simg.stat().st_size / (1024**3):.2f} GiB on disk -> 16.00 GiB logical')

    # 2. Verify every required executable has 0755 mode inside rootfs.ext4
    must_exec = [
        '/usr/sbin/init',
        '/usr/sbin/poweroff',
        '/usr/sbin/reboot',
        '/usr/sbin/halt',
        '/usr/sbin/ktr2-steam-storage',
        '/usr/sbin/ktr2-steam-seed-install',
        '/usr/sbin/ktr2-game-session',
        '/usr/sbin/ktr2-game-mode',
        '/usr/sbin/ktr2-steam-client',
        '/usr/sbin/ktr2-battery-daemon',
        '/usr/sbin/ktr2-boostd',
        '/usr/sbin/ktr2-steamos-manager',
        '/usr/sbin/ktr2-hotplugd',
        '/usr/bin/steamos-session-select',
        '/usr/bin/steamos-polkit-helpers/steamos-priv-write',
        '/usr/bin/steamos-polkit-helpers/steamos-set-timezone',
        '/usr/sbin/ktr2-bt-bridge',
        '/usr/libexec/bluetooth/bluetoothd',
        '/usr/sbin/ktr2-volumed',
        '/usr/sbin/ktr2-nm-migrate',
        '/usr/sbin/ktr2-input-seat',
        '/usr/sbin/ktr2-inputd',
        '/usr/sbin/ktr2-kms-handoff',
        '/usr/sbin/ktr2-powerbuttond',
        '/usr/sbin/ktr2-haptic',
        '/usr/sbin/ktr2-wifi',
        '/usr/sbin/ktr2-wifi-dhcp-hook',
        '/usr/sbin/ktr2-wifi-nvram-power',
        '/usr/sbin/ktr2-console',
        '/usr/sbin/ktr2-login',
        '/usr/sbin/ktr2-suspend',
        '/usr/sbin/ktr2-bootstrap-check',
        '/etc/init.d/ktr2-rcS',
        '/usr/bin/gamescope',
        '/usr/bin/mangoapp',
        '/usr/libexec/mangoapp.bin',
        '/usr/sbin/NetworkManager',
        '/usr/libexec/upowerd',
        '/usr/lib/polkit-1/polkitd',
        '/usr/bin/pipewire',
        '/usr/bin/wireplumber',
        '/usr/bin/wpctl',
    ]
    for p in must_exec:
        st = debugfs_stat(img, p)
        require('Type: regular' in st and 'Mode:  0755' in st, f'Bad mode/type for {p}:\n{st}')
    require(b'exec /bin/busybox init' in debugfs_cat(img, '/usr/sbin/init'), '/usr/sbin/init is not BusyBox wrapper')
    print(f'[OK] All {len(must_exec)} critical binaries/scripts verified regular 0755 (BusyBox init intact)')

    # 3. Verify RO-safe symlinks, pipewire-pulse symlink & Beijing timezone
    for link_path, target in (('/etc/resolv.conf', '/run/ktr2/resolv.conf'),
                              ('/etc/asound.conf', '/run/ktr2/asound.conf'),
                              ('/etc/NetworkManager/system-connections', '/run/ktr2/nm-connections'),
                              ('/var/lib/NetworkManager', '/run/ktr2/NetworkManager'),
                              ('/var/lib/upower', '/run/ktr2/upower'),
                              ('/var/lib/bluetooth', '/run/ktr2/bluetooth'),
                              ('/etc/localtime', '/usr/share/zoneinfo/Asia/Shanghai'),
                              ('/usr/bin/pipewire-pulse', 'pipewire')):
        st = debugfs_stat(img, link_path)
        require('Type: symlink' in st and f'Fast link dest: "{target}"' in st,
                f'Symlink mismatch for {link_path}:\n{st}')
    require(debugfs_cat(img, '/etc/timezone') == b'Asia/Shanghai\n', '/etc/timezone not Asia/Shanghai')
    print('[OK] RO-safe symlinks (resolv/asound/NM/UPower) and Asia/Shanghai timezone verified')

    # 4. Verify configs and all Dec 5-6 optimizations
    hosts = debugfs_cat(img, '/etc/hosts').decode('utf-8')
    require('ktr2-linux' in hosts, '/etc/hosts missing ktr2-linux')
    require(debugfs_cat(img, '/etc/ktr2-local-login') == b'root\n', 'login mode not root')
    require(b'ktr2-auto-format-steam-tail-v1' in debugfs_cat(img, '/etc/ktr2/auto-format-steam-tail'),
            'auto-format marker missing')
    weston_ini = debugfs_cat(img, '/etc/ktr2/weston.ini').decode('utf-8')
    require('transform=normal' in weston_ini and 'repaint-window=5' in weston_ini and 'ktr2-weston-pm.so' in weston_ini,
            f'weston.ini missing GPU rotation / repaint-window=5 / ktr2-weston-pm.so:\n{weston_ini}')
    game_mode = debugfs_cat(img, '/usr/sbin/ktr2-game-mode').decode('utf-8')
    require('--force-orientation right' in game_mode and '--force-vulkan-realtime' in game_mode
            and '-W 1620 -H 1080 -w 1080 -h 720' in game_mode and '--mangoapp' in game_mode
            and '--backend ktr2kms' in game_mode and '--run-direct' in game_mode,
            'ktr2-game-mode missing direct-KMS / GPU orientation / realtime / 1620x1080->1080x720 / mangoapp flags')
    require('PANVK_KBASE_KCPU_SYNC=1' in game_mode and 'PANVK_DESC_POOL_HINT=1' in game_mode
            and 'PANVK_WSI_SW_CACHED=1' in game_mode,
            'ktr2-game-mode PanVK flags mismatch (PANVK_WSI_SW_CACHED=1 required for 2x faster 1080x1620 SW WSI)')
    game_session = debugfs_cat(img, '/usr/sbin/ktr2-game-session').decode('utf-8')
    require('chrt -r -p' in game_session and 'tune_game_threads' in game_session
            and 'ulimit -n 524288' in game_session and '/run/ktr2/ui.active' in game_session
            and '--run-direct' in game_session and 'ktr2-kms-handoff' in game_session,
            'ktr2-game-session missing direct-KMS / SCHED_RR compositor / ui.active / ulimit -n 524288')
    rcs = debugfs_cat(img, '/etc/init.d/ktr2-rcS').decode('utf-8')
    require('sched_pelt_multiplier' in rcs and '13000000\\.mali' in rcs and 'chrt -r -p 12' in rcs
            and 'max_map_count' in rcs and 'ktr2-inputd' in rcs and 'ktr2-hotplugd' in rcs
            and 'dma_heap/system-uncached' in rcs and 'no-respawn' in rcs
            and '--run-direct' in rcs and 'ktr2-kms-handoff' in rcs
            and "grep -q 'Music'" in rcs,
            'ktr2-rcS missing required init / direct-KMS / oca72xxx firmware-check hooks')
    volumed = debugfs_cat(img, '/usr/sbin/ktr2-volumed').decode('utf-8')
    require('oca72xxx_profile_switch' not in volumed and 'oca72xxx_pa_switch' not in volumed
            and '/sys/bus/i2c/devices/' in volumed,
            'ktr2-volumed must not access dangling ALSA oca72xxx_* kcontrols (slab UAF reboot bug)')
    mdev_conf = debugfs_cat(img, '/etc/mdev.conf').decode('utf-8')
    require('fuse 0:0 0666' in mdev_conf, '/etc/mdev.conf missing fuse 0:0 0666 rule')
    steam_client = debugfs_cat(img, '/usr/sbin/ktr2-steam-client').decode('utf-8')
    require('--gpu-rasterization-msaa-sample-count=0' in steam_client
            and '--max-semi-space-size=64,--no-flush-bytecode' in steam_client
            and 'V8TurboFastApiCalls' in steam_client
            and 'DirectCompositorThreadIpc' in steam_client
            and 'KTR2_ALLOW_ZINK_KOPPER=0' in steam_client
            and 'dxvk.enablePresentWait = False' in steam_client
            and '--disable-smooth-scrolling' not in steam_client
            and 'sdkarm64' in steam_client
            and 'Proton-ARM64-Direct' in steam_client
            and 'CompatToolMapping' in steam_client
            and 'External: gamescope|||Windowed' in steam_client,
            'ktr2-steam-client missing smooth scroll / DXVK pipelining / MSAA=0 / V8 64M / Proton ARM64 Direct')
    mango_sh = debugfs_cat(img, '/usr/bin/mangoapp').decode('utf-8')
    require('GALLIUM_DRIVER=zink' in mango_sh and 'libktr2_mango_hw.so' in mango_sh,
            'mangoapp wrapper missing Zink / libktr2_mango_hw.so')
    for cfg in ('/etc/dbus-1/system.d/ktr2-bluetooth.conf',
                '/etc/dbus-1/system.d/ktr2-steamos-system.conf',
                '/etc/bluetooth/main.conf',
                '/etc/wireplumber/bluetooth.lua.d/51-ktr2-bluetooth.lua',
                '/etc/NetworkManager/conf.d/99-ktr2.conf',
                '/etc/NetworkManager/dispatcher.d/99-ktr2-wifi-tune',
                '/etc/pipewire/pipewire.conf.d/10-ktr2-alsa.conf'):
        st = debugfs_stat(img, cfg)
        require('Type: regular' in st, f'Missing config: {cfg}')
    ps_st = subprocess.run(['/usr/sbin/debugfs', '-R', 'stat /etc/NetworkManager/conf.d/default-wifi-powersave-on.conf', str(img)],
                           capture_output=True, text=True)
    require('Type: regular' not in ps_st.stdout, 'default-wifi-powersave-on.conf must be removed')
    bt_main = debugfs_cat(img, '/etc/bluetooth/main.conf').decode('utf-8')
    require('FastConnectable = false' in bt_main, 'bluetooth main.conf must disable FastConnectable')
    shadow = debugfs_cat(img, '/etc/shadow').decode('utf-8')
    root_line = next(l for l in shadow.splitlines() if l.startswith('root:'))
    require(root_line.split(':')[1].startswith('$6$'), 'root shadow SHA-512 hash missing')
    print('[OK] All configs, Dec 5-6 sleep/audio/UI/Zink optimizations, and root shadow hash verified')

    # 5. Verify staged factory + LPM/PM2/charger kernel modules & depmod
    dep = debugfs_cat(img, f'/lib/modules/{KVER}/modules.dep').decode('utf-8')
    required_mods = (
        'mediatek-cpufreq-hw.ko', 'mtk-dvfsrc-start.ko', 'zsmalloc.ko', 'zram.ko',
        'rtc-mt6685.ko', 'mt6375-battery.ko', 'thermal_interface.ko', 'soc_temp_lvts.ko',
        'pmic_temp.ko', 'thermal-generic-adc.ko', 'board_temp.ko', 'mtk-pwm.ko',
        'gpd_fan.ko', 'xhci-mtk-hcd-v2.ko', 'usbnet.ko', 'cdc_ether.ko', 'cdc_ncm.ko',
        'hidp.ko', 'btbcm.ko', 'btqca.ko', 'hci_uart.ko', 'rfcomm.ko',
        'mtk-lpm.ko', 'lpm-gov-MHSP.ko', 'clkbuf.ko', 'mtk_dcm.ko', 'mt6878_dcm.ko',
        'mtk-vmm-spm.ko', 'clk-disable-unused.ko', 'mtk-pm-domain-disable-unused.ko',
        'adapter_class.ko', 'mtk_charger_framework.ko', 'mtk_pd_charging.ko', 'hl7139.ko',
    )
    for mod in required_mods:
        require(mod in dep, f'Missing {mod} in modules.dep')
    require('zram.ko: extra/zsmalloc.ko' in dep, 'zram->zsmalloc dependency missing in modules.dep')
    require('Type: regular' in debugfs_stat(img, '/lib/firmware/ocs72xxx_cf.bin'),
            '/lib/firmware/ocs72xxx_cf.bin missing from rootfs.ext4')
    print(f'[OK] All {len(required_mods)} kernel modules (factory + LPM/PM2/charger) & ocs72xxx firmware verified')

    # 6. Verify gamescope-kbase-v6 (direct KMS), shared libs, & Steam seed
    for dst, src in (
        ('/usr/bin/gamescope', OUT / 'gamescope-kbase-v6'),
        ('/usr/sbin/ktr2-kms-handoff', REPO / 'rootfs/usr/sbin/ktr2-kms-handoff'),
        ('/usr/lib/aarch64-linux-gnu/libktr2_sysvipc.so', REPO / 'rootfs/usr/lib/aarch64-linux-gnu/libktr2_sysvipc.so'),
        ('/usr/lib/aarch64-linux-gnu/libktr2_mango_hw.so', REPO / 'rootfs/usr/lib/aarch64-linux-gnu/libktr2_mango_hw.so'),
        ('/usr/lib/aarch64-linux-gnu/weston/ktr2-weston-pm.so', REPO / 'rootfs/usr/lib/aarch64-linux-gnu/weston/ktr2-weston-pm.so'),
    ):
        got = hashlib.sha256(debugfs_cat(img, dst)).hexdigest()
        exp = hashlib.sha256(src.read_bytes()).hexdigest()
        require(got == exp, f'{dst} sha256 mismatch: {got} != {exp}')
    seed_st = debugfs_stat(img, '/opt/ktr2/steam-seed.tar.gz')
    require('Size: 1083659298' in seed_st, 'steam-seed.tar.gz size mismatch')
    print('[OK] gamescope-kbase-v6 (direct KMS), ktr2-kms-handoff, libktr2_sysvipc, libktr2_mango_hw, ktr2-weston-pm, and Steam ARM64 seed verified')

    # 7. Verify initramfs inside init_boot_a
    sys.path.insert(0, str(REPO / 'tools'))
    from inspect_boot_chain import decode_ramdisk, cpio_entries
    init_data = init_img.read_bytes()
    rd_size = struct.unpack_from('<I', init_data, 12)[0]
    entries = {name: content for name, mode, content in cpio_entries(decode_ramdisk(init_data[4096:4096 + rd_size]))}
    require(entries.get('etc/ktr2/internal-root.policy') == b'ktr2-internal-root-v2\nname=userdata\nmin_size_sectors=33554432\n',
            'init_boot_a missing v2 universal userdata policy')
    require(b'mode=0755,size=512m' in entries['init'] and b'/dev/shm' in entries['init'],
            'init ELF missing 512m /run or /dev/shm fix')
    require(len(entries.get('lib/firmware/ocs72xxx_cf.bin', b'')) == 1076,
            'init_boot_a missing ocs72xxx_cf.bin speaker PA firmware')
    sp_init = SP_FLASH / f'init_boot_a_q10_6g128_linux_{TAG}.img'
    require(sp_init.read_bytes() == init_data, 'SP_Flash init_boot_a mismatch')
    sp_boot = SP_FLASH / f'boot_a_q10_6g128_linux_{TAG}.img'
    require(sp_boot.read_bytes() == boot_img.read_bytes(), 'SP_Flash boot_a mismatch')
    print('[OK] init_boot_a & boot_a verified intact')

    # 8. Verify active SP Flash 6+128 scatter, active-profile.json, & CLI XML
    entry = ET.parse(SP_FLASH / 'download_agent/flash.xml').getroot()
    scatter_rel = entry.findtext('scatter')
    scatter_path = (SP_FLASH / 'download_agent' / scatter_rel).resolve()
    require(scatter_path.name == f'MT6878-6g128-linux-steam-3part-{TAG}-scatter.xml',
            f'Unexpected active scatter: {scatter_path}')
    sroot = ET.parse(scatter_path).getroot()
    stores = sroot.findall('storage_type')
    require(len(stores) == 1 and stores[0].get('name') == 'UFS', 'Scatter must be UFS-only')
    parts = stores[0].findall('partition_index')
    require(len(parts) == 77, f'Expected 77 factory 6+128 entries, got {len(parts)}')
    selected = {p.findtext('partition_name'): (p.findtext('linear_start_addr'), p.findtext('file_name'))
                for p in parts if p.findtext('is_download') == 'true'}
    require(selected == {
        'boot_a': ('0x29a00000', f'boot_a_q10_6g128_linux_{TAG}.img'),
        'init_boot_a': ('0x31a00000', f'init_boot_a_q10_6g128_linux_{TAG}.img'),
        'userdata': ('0x28d000000', f'userdata_q10_6g128_linux_{TAG}.simg'),
    }, f'Unexpected scatter downloads: {selected}')
    for _, fname in selected.values():
        require((SP_FLASH / fname).is_file(), f'Missing SP_Flash file: {fname}')
    sp_simg = SP_FLASH / f'userdata_q10_6g128_linux_{TAG}.simg'
    require(sp_simg.stat().st_size == simg.stat().st_size,
            f'SP_Flash sparse size mismatch: {sp_simg.stat().st_size} != {simg.stat().st_size}')
    ap = json.loads((SP_FLASH / 'active-profile.json').read_text(encoding='utf-8'))
    require(ap['profile'] == f'linux-steam-q10-6g128-3part-{TAG}'
            and ap['scatter'] == scatter_path.name
            and ap['files']['userdata']['bytes'] == sp_simg.stat().st_size
            and len(ap['files']['userdata']['sha256']) == 64,
            'active-profile.json metadata mismatch')
    cli_xml = ET.parse(OUT / 'write-linux-6g128-3part.xml').getroot()
    pts = [el.get('name') for el in cli_xml.findall('.//pt')]
    require(pts == ['boot_a', 'init_boot_a', 'userdata'], f'Unexpected CLI partition list: {pts}')
    print(f'[OK] Active SP Flash 6+128 {TAG} scatter, active-profile.json, CLI XML & sparse image verified')
    print('ALL_CHECKS_PASSED')


if __name__ == '__main__':
    main()
