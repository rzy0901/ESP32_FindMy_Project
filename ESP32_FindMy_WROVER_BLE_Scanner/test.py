"""
ESP32 BLE serial -> CSV (+ optional live plot)

Usage:
  python test.py --com COM8                      # default: live plot ON
  python test.py --com COM8 --no-plot            # headless
  python test.py --com COM8 --rssi -70           # custom threshold
  python test.py --com COM8 --mac DA:BC:..       # filter single MAC

Outputs:
  ble_all_<ts>.csv   all BLE ads
  ble_lost_<ts>.csv  ads where payload contains FF4C0012 AND RSSI >= --rssi
"""

import argparse
import csv
import os
import sys
import threading
import time
from collections import defaultdict
from datetime import datetime, timedelta, timezone

import serial

DEFAULT_HEADER = [
    'PC_Beijing_Time', 'Time (us)', 'Address', 'RSSI (dBm)', 'Raw Data',
    'adv_data_len', 'scan_rsp_len', 'Connectable', 'Addr Type', 'Adv Event Type',
]

BJ_TZ = timezone(timedelta(hours=8))


# ─────────────── 串口读取 + CSV 写入 ───────────────
def reader_loop(ser, w_all, f_all, w_lost, f_lost, args, target_mac, plot_data, stats, lock):
    n_total = 0
    n_lost = 0
    debug_left = 50           # 前 50 行原始串口数据强制打印
    last_data_t = time.time()
    no_data_warned = False

    while True:
        try:
            raw = ser.readline().decode(errors='ignore').strip()
        except Exception as e:
            print(f"[serial err] {e}", file=sys.stderr)
            return

        if not raw:
            if not no_data_warned and time.time() - last_data_t > 10:
                print(f"[warn] {int(time.time() - last_data_t)}s no serial data — "
                      f"check power/cable/baud, or press EN/RST on the board")
                no_data_warned = True
            continue

        last_data_t = time.time()
        no_data_warned = False

        # 前 50 行原始输出（含 [boot]/[alive] 等诊断）
        if debug_left > 0:
            print(f"[raw] {raw}")
            debug_left -= 1
            if debug_left == 0:
                print("[raw] ... (further raw lines suppressed; only [lost]/[warn] will print)")

        # 跳过非数据行（boot log / alive 心跳 / 表头）
        fields = raw.split(',')
        if len(fields) < 4 or not fields[0].isdigit():
            continue

        now_dt  = datetime.now(BJ_TZ)
        now_str = now_dt.strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]
        row     = [now_str] + fields

        # 1) 写所有广播
        w_all.writerow(row); f_all.flush()
        n_total += 1

        # 2) 过滤 lost device
        mac      = fields[1].upper()
        try:
            rssi = int(fields[2])
        except ValueError:
            continue
        raw_data = fields[3]

        if 'FF4C0012' not in raw_data:           continue
        if rssi < args.rssi:                     continue
        if target_mac and mac != target_mac:     continue

        w_lost.writerow(row); f_lost.flush()
        n_lost += 1
        print(f"[lost] {now_str} {mac} rssi={rssi}  total={n_total} lost={n_lost}")

        with lock:
            stats['total'] = n_total
            stats['lost']  = n_lost
            if stats['t0'] is None:
                stats['t0'] = now_dt
            plot_data[mac]['t'].append(now_dt)
            plot_data[mac]['r'].append(rssi)


# ─────────────── matplotlib 实时图 ───────────────
def run_plot(plot_data, stats, lock, rssi_thresh):
    import matplotlib.pyplot as plt
    import matplotlib.animation as animation
    import matplotlib.dates as mdates
    import numpy as np

    fig, ax = plt.subplots(figsize=(11, 6))
    ax.set_xlabel('Time (Beijing)')
    ax.set_ylabel('RSSI (dBm)')
    ax.set_ylim(-100, -20)
    ax.grid(True, alpha=0.3)
    ax.xaxis.set_major_formatter(mdates.DateFormatter('%H:%M:%S'))
    ax.axhline(y=rssi_thresh, color='gray', ls='--', alpha=0.5,
               label=f'threshold ({rssi_thresh} dBm)')

    lines = {}
    cmap  = plt.get_cmap('tab10')

    def update(_frame):
        with lock:
            snap = {m: (list(d['t']), list(d['r'])) for m, d in plot_data.items()}
            n_total, n_lost, t0 = stats['total'], stats['lost'], stats['t0']

        if not snap:
            ax.set_title(f'Waiting for lost devices...  total scanned: {n_total}')
            return list(lines.values())

        latest = t0
        for mac, (ts, rs) in snap.items():
            if mac not in lines:
                ln, = ax.plot([], [], '-o', ms=4, lw=1.2,
                              color=cmap(len(lines) % 10), label=mac)
                lines[mac] = ln
            lines[mac].set_data(ts, rs)
            if ts and (latest is None or ts[-1] > latest):
                latest = ts[-1]

        if t0 and latest:
            ax.set_xlim(t0 - timedelta(seconds=2), latest + timedelta(seconds=2))

        rows = [f'{m}: now={r[-1]:>4d}  avg={np.mean(r):6.1f}  n={len(r)}'
                for m, (_, r) in snap.items() if r]
        ax.set_title(f'Lost RSSI  total={n_total}  lost={n_lost}\n' + '\n'.join(rows[:4]),
                     fontsize=10, family='monospace')
        ax.legend(loc='lower left', fontsize=8)
        fig.autofmt_xdate()
        return list(lines.values())

    ani = animation.FuncAnimation(fig, update, interval=500, blit=False, cache_frame_data=False)
    try:
        plt.show()
    except KeyboardInterrupt:
        pass
    finally:
        out = f'rssi_vs_time_{datetime.now().strftime("%Y%m%d_%H%M%S")}.png'
        try:
            fig.savefig(out, dpi=120, bbox_inches='tight')
            print(f'[saved] {out}')
        except Exception:
            pass


# ─────────────── main ───────────────
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--com',      required=True, help='Serial port, e.g. COM8 or /dev/cu.usbserial-0001')
    ap.add_argument('--baud',     type=int, default=115200)
    ap.add_argument('--csv-all',  default=None)
    ap.add_argument('--csv-lost', default=None)
    ap.add_argument('--rssi',     type=int, default=-40)
    ap.add_argument('--mac',      default=None)
    ap.add_argument('--no-plot',  action='store_true', help='Disable live plot')
    args = ap.parse_args()

    ts = datetime.now().strftime('%Y%m%d_%H%M%S')
    csv_all  = args.csv_all  or f'ble_all_{ts}.csv'
    csv_lost = args.csv_lost or f'ble_lost_{ts}.csv'
    target_mac = args.mac.upper() if args.mac else None

    print(f"[serial]   {args.com} @ {args.baud}")
    print(f"[csv:all ] {os.path.abspath(csv_all)}")
    print(f"[csv:lost] {os.path.abspath(csv_lost)}  (RSSI >= {args.rssi}, MAC={args.mac or 'any'})")
    print(f"[plot]     {'OFF' if args.no_plot else 'ON'}")

    try:
        ser = serial.Serial(args.com, args.baud, timeout=1)
    except serial.SerialException as e:
        print(f"[error] cannot open serial: {e}", file=sys.stderr)
        sys.exit(1)

    f_all  = open(csv_all,  'w', newline='', encoding='utf-8')
    f_lost = open(csv_lost, 'w', newline='', encoding='utf-8')
    w_all  = csv.writer(f_all);  w_all.writerow(DEFAULT_HEADER);  f_all.flush()
    w_lost = csv.writer(f_lost); w_lost.writerow(DEFAULT_HEADER); f_lost.flush()

    plot_data = defaultdict(lambda: {'t': [], 'r': []})
    stats     = {'total': 0, 'lost': 0, 't0': None}
    lock      = threading.Lock()

    if args.no_plot:
        # 单线程模式：reader 跑在主线程
        try:
            reader_loop(ser, w_all, f_all, w_lost, f_lost, args, target_mac,
                        plot_data, stats, lock)
        except KeyboardInterrupt:
            pass
    else:
        # 双线程模式：reader 后台跑，matplotlib 在主线程（macOS GUI 要求）
        t = threading.Thread(
            target=reader_loop,
            args=(ser, w_all, f_all, w_lost, f_lost, args, target_mac,
                  plot_data, stats, lock),
            daemon=True,
        )
        t.start()
        run_plot(plot_data, stats, lock, args.rssi)

    print(f"\n[saved] {csv_all}")
    print(f"[saved] {csv_lost}")
    try:
        ser.close()
        f_all.close()
        f_lost.close()
    except Exception:
        pass


if __name__ == '__main__':
    main()
