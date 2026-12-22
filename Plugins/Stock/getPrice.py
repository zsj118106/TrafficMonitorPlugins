import mmap
import ctypes
# from pytdx.hq import TdxHq_API   # 原 TCP 通道：0x053E/0x052D/0x0FC5 已被服务端拒绝，停用
import time
import win32event
import configparser
import os
import requests
import threading
import socket as _socket
from datetime import datetime

# ===================== HTTP 行情通道（替代已失效的通达信 TCP 协议） =====================
# 背景：通达信 7709 服务器的 0x053E(五档快照)/0x052D(K线)/0x0FC5(分笔) 已拒绝旧版客户端，
#       返回"合法但零长度"的数据体，pytdx 解析为 []。连接照常成功，故无法靠换服务器自愈。
# 方案：快照走腾讯 qt.gtimg.cn（含五档/内外盘/成交额），分笔走东方财富 push2 details。
#       对外接口与 pytdx.TdxHq_API 完全一致，共享内存组包与 MFC 侧代码无需任何改动。
# ======================================================================================
HTTP_TIMEOUT = (3.05, 5)
HTTP_UA = {
    "User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64)",
    "Referer": "https://finance.qq.com/",
}
_http_session = requests.Session()
_http_session.headers.update(HTTP_UA)
_last_vol_cache = {}


def _hf(x, default=0.0):
    try:
        return float(x)
    except (TypeError, ValueError):
        return default


def _hi(x, default=0):
    try:
        return int(float(x))
    except (TypeError, ValueError):
        return default


class _AlwaysAliveSock(object):
    """占位 socket：让宿主 _sock_alive() 的存活探测恒为真，避免无谓重建。"""

    def setblocking(self, flag):
        pass

    def settimeout(self, t):
        pass

    def gettimeout(self):
        return HTTP_TIMEOUT[1]

    def recv(self, n, flags=0):
        raise BlockingIOError


class HttpQuoteAPI(object):
    """pytdx.TdxHq_API 的等价替身（HTTP 版）"""

    def __init__(self, *args, **kwargs):
        self._sock = _AlwaysAliveSock()
        self._lock = threading.Lock()
        self.ip = "http"
        self.port = 0
        self.last_error = ""

    # ---------------- 与 pytdx 同名接口 ----------------
    def connect(self, ip="", port=0, time_out=3):
        return True

    def close(self):
        return None

    def disconnect(self):
        return None

    def get_security_quotes(self, all_stock, code=None):
        if code is not None:
            all_stock = [(all_stock, code)]
        elif isinstance(all_stock, (list, tuple)) and len(all_stock) == 2 \
                and isinstance(all_stock[0], int):
            all_stock = [all_stock]

        out = []
        for i in range(0, len(all_stock), 60):     # 腾讯单次建议 <= 60 只
            out.extend(self._fetch_qq(all_stock[i:i + 60]))
        return out

    def get_transaction_data(self, market, code, start, count):
        """分笔成交（最新在末尾）。返回时间升序，字段与 pytdx 一致。"""
        count = max(1, min(int(count), 8000))
        try:
            r = _http_session.get(
                "https://push2.eastmoney.com/api/qt/stock/details/get",
                params={
                    "secid": "%d.%s" % (1 if int(market) == 1 else 0, code),
                    "fields1": "f1,f2,f3,f4",
                    "fields2": "f51,f52,f53,f54,f55",
                    "pos": -count,
                    "ut": "fa5fd1943c7b386f172d6893dbfba10b",
                    "_": int(time.time() * 1000),
                },
                timeout=HTTP_TIMEOUT,
            )
            js = r.json()
        except Exception as e:
            self.last_error = "details: %s" % e
            return None

        data = (js or {}).get("data") or {}
        rows = data.get("details") or []
        if not rows:
            return []

        res = []
        for line in rows:
            p = line.split(",")
            if len(p) < 5:
                continue
            tm = p[0].strip()              # 形如 "13:18:46"，保留秒
            price = _hf(p[1])
            vol = _hi(p[2])                # 单位：手
            bs = _hi(p[4])
            # 东财方向 1=主动买 2=主动卖 -> pytdx: 0=买 1=卖 2=中性
            buyorsell = 0 if bs == 1 else (1 if bs == 2 else 2)
            res.append({
                "time": tm,
                "price": price,
                "vol": vol,
                "buyorsell": buyorsell,
                "num": vol,
                "last_close": _hf(data.get("prePrice")),
            })
        return res

    # ---------------- 内部实现 ----------------
    @staticmethod
    def _symbol(market, code):
        return ("sh" if int(market) == 1 else "sz") + str(code)

    def _fetch_qq(self, batch):
        syms = [self._symbol(m, c) for m, c in batch]
        try:
            r = _http_session.get("https://qt.gtimg.cn/q=" + ",".join(syms),
                                  timeout=HTTP_TIMEOUT)
            r.encoding = "gbk"
            text = r.text
        except Exception as e:
            self.last_error = "qq: %s" % e
            return []

        result = []
        for line in text.strip().split(";"):
            line = line.strip()
            if "=" not in line or '="' not in line:
                continue
            var_name = line.split("=", 1)[0].strip()      # 形如 v_sh513060
            mkt = 1 if "sh" in var_name else 0
            f = line.split('="', 1)[1].rstrip('"').split("~")
            if len(f) < 38:
                continue

            price = _hf(f[3])
            last_close = _hf(f[4])
            if price <= 0:                                # 停牌/无成交用昨收兜底
                price = last_close

            # f[35] = "现价/成交量(手)/成交额(元)"
            amount = 0.0
            parts = f[35].split("/")
            if len(parts) >= 3:
                amount = _hf(parts[2])
            if amount <= 0:
                amount = _hf(f[37]) * 10000.0

            def lv(pi, vi):
                return _hf(f[pi]), _hi(f[vi])

            b1, bv1 = lv(9, 10)
            b2, bv2 = lv(11, 12)
            b3, bv3 = lv(13, 14)
            b4, bv4 = lv(15, 16)
            b5, bv5 = lv(17, 18)
            a1, av1 = lv(19, 20)
            a2, av2 = lv(21, 22)
            a3, av3 = lv(23, 24)
            a4, av4 = lv(25, 26)
            a5, av5 = lv(27, 28)

            result.append({
                "market": mkt,
                "code": f[2],
                "active1": 0,
                "price": price,
                "last_close": last_close,
                "open": _hf(f[5]),
                "high": _hf(f[33]),
                "low": _hf(f[34]),
                "servertime": f[30],
                "vol": _hi(f[6]),                 # 手
                "cur_vol": _hi(f[6]) - _last_vol_cache.get(f[2], _hi(f[6])),
                "amount": amount,                 # 元
                "s_vol": _hi(f[8]),               # 内盘
                "b_vol": _hi(f[7]),               # 外盘
                "bid1": b1, "bid_vol1": bv1,
                "bid2": b2, "bid_vol2": bv2,
                "bid3": b3, "bid_vol3": bv3,
                "bid4": b4, "bid_vol4": bv4,
                "bid5": b5, "bid_vol5": bv5,
                "ask1": a1, "ask_vol1": av1,
                "ask2": a2, "ask_vol2": av2,
                "ask3": a3, "ask_vol3": av3,
                "ask4": a4, "ask_vol4": av4,
                "ask5": a5, "ask_vol5": av5,
            })
            _last_vol_cache[f[2]] = _hi(f[6])
        return result
# ===================== HTTP 行情通道定义结束 =====================

MAX_WATCH_NUM = 32
# 双缓冲事件定义
EVENT_NAME_A = "Local\\TdxQuoteEventA"
EVENT_NAME_B = "Local\\TdxQuoteEventB"
# 双缓冲共享内存名
SHARE_NAME = "Local\\TdxQuoteShareDoubleBuf"
# ===================== 分笔tick采集配置 =====================
DB_FILE = "stock_trades.db"
TABLE_NAME = "tick_trade"
PER_MINUTE_MAX = 100
API_MAX_COUNT = 2000
API_MIN_COUNT = 100
MAX_MEM_TICK = 200
SOCKET_TIMEOUT = 5.0
# ============ 断网恢复相关配置 ============
EMPTY_STREAK_THRESHOLD = 3        # 连续空返回多少次判定连接失效
WATCHDOG_IDLE_SECONDS = 60        # 多久没有成功写入就强制重建
PAGE_FETCH_SIZE = 800             # 分页回补时单页拉取条数
# =============================================
# ============ tick 采集标的白名单 ============
# 只对列表内的纯代码(不带市场前缀)执行分笔tick采集。
TICK_WATCH_CODES = [    
    "513060",
    "513770"  
]
# =============================================
class QuoteItem(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("code", ctypes.c_char * 16),
        ("name", ctypes.c_char * 32),
        ("price", ctypes.c_double),
        ("open", ctypes.c_double),
        ("high", ctypes.c_double),
        ("low", ctypes.c_double),
        ("pre_close", ctypes.c_double),
        ("bid1", ctypes.c_double),
        ("bid_vol1", ctypes.c_longlong),
        ("bid2", ctypes.c_double),
        ("bid_vol2", ctypes.c_longlong),
        ("bid3", ctypes.c_double),
        ("bid_vol3", ctypes.c_longlong),
        ("bid4", ctypes.c_double),
        ("bid_vol4", ctypes.c_longlong),
        ("bid5", ctypes.c_double),
        ("bid_vol5", ctypes.c_longlong),
        ("ask1", ctypes.c_double),
        ("ask_vol1", ctypes.c_longlong),
        ("ask2", ctypes.c_double),
        ("ask_vol2", ctypes.c_longlong),
        ("ask3", ctypes.c_double),
        ("ask_vol3", ctypes.c_longlong),
        ("ask4", ctypes.c_double),
        ("ask_vol4", ctypes.c_longlong),
        ("ask5", ctypes.c_double),
        ("ask_vol5", ctypes.c_longlong),
        ("vol", ctypes.c_longlong),
        ("amount", ctypes.c_double),
        ("inner_vol", ctypes.c_longlong),
        ("outer_vol", ctypes.c_longlong),
        ("cur_vol", ctypes.c_longlong),
    ]


class ShareMemHeader(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("seq", ctypes.c_uint),
        ("item_count", ctypes.c_int),
        ("items", QuoteItem * MAX_WATCH_NUM)
    ]


SERVER_LIST = [    
	("114.28.173.139", 7709),
    ("113.105.142.116", 7709),
    ("124.71.180.111", 7709),
    ("112.74.187.171", 7709),
    ("182.92.87.171", 7709),	
	("115.238.56.198", 7709),
	("119.147.212.81", 7709),
    ("218.75.126.9", 7709),
    ("180.153.18.170", 7709),
    ("115.238.90.165", 7709),
    ("14.17.75.71", 7709)    
]

REFRESH_INTERVAL_TRADE = 1.0
REFRESH_INTERVAL_IDLE = 10.0
api = HttpQuoteAPI()
current_server_idx = 0
single_buf_size = ctypes.sizeof(ShareMemHeader)
double_buf_size = single_buf_size * 2
mm = mmap.mmap(-1, double_buf_size, SHARE_NAME)
h_event_a = win32event.CreateEvent(None, False, False, EVENT_NAME_A)
h_event_b = win32event.CreateEvent(None, False, False, EVENT_NAME_B)
seq = 0
quote_cache = {}
code2name = {}
low_data_count = 0
LOW_DATA_THRESHOLD = 2
MIN_VALID_COUNT = 3
conn_start_time = time.time()
MAX_CONN_SECONDS = 300
name_cache_loaded = False
active_write_buf = 0
last_buf_snapshot = b""
api_connected_event = threading.Event()
thread_exit_event = threading.Event()


def _parse_hhmm(tm_str: str):
    """兼容 'HH:MM' 和 'HH:MM:SS'，返回 (hh, mm) 或 None"""
    if not tm_str:
        return None
    parts = tm_str.strip().split(":")
    if len(parts) < 2:
        return None
    try:
        hh = int(parts[0])
        mm = int(parts[1])
    except ValueError:
        return None
    if not (0 <= hh <= 23 and 0 <= mm <= 59):
        return None
    return hh, mm


def is_trade_time() -> bool:
    now = datetime.now()
    total_min = now.hour * 60 + now.minute
    morning = 9*60+30 <= total_min < 11*60+30
    afternoon = 13*60 <= total_min < 15*60
    return morning or afternoon


def allow_preload_today_tick() -> bool:
    """09:30~24:00允许预拉今日tick；00:00‑09:29禁止，防止拿到昨日tick写入今日日期"""
    now = datetime.now()
    total_min = now.hour * 60 + now.minute
    return total_min >= (9 * 60 + 30)


def get_today_trade_date():
    return datetime.now().strftime("%Y-%m-%d")


def hhmm_to_total_min(s: str) -> int:
    p = _parse_hhmm(s)
    if p is None:
        return 0
    return p[0] * 60 + p[1]


def get_session(tm_str: str):
    p = _parse_hhmm(tm_str)
    if p is None:
        return None
    total = p[0] * 60 + p[1]
    m_s = 9 * 60 + 30
    m_e = 11 * 60 + 30
    a_s = 13 * 60
    a_e = 15 * 60
    if m_s <= total <= m_e:
        return "AM"
    elif a_s <= total <= a_e:
        return "PM"
    return None


def init_db_tick():
    import sqlite3
    conn = sqlite3.connect(DB_FILE)
    cur = conn.cursor()
    cur.execute(f'''
CREATE TABLE IF NOT EXISTS {TABLE_NAME} (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    code TEXT NOT NULL,
    trade_date TEXT NOT NULL,
    time_key TEXT NOT NULL,
    price REAL NOT NULL,
    vol INTEGER NOT NULL,
    buyorsell INTEGER NOT NULL
);
    ''')
    cur.execute('''
CREATE INDEX IF NOT EXISTS idx_tick_code_date ON tick_trade(code, trade_date, id DESC);
''')
    # 防重复（旧库已有数据不会自动去重，仅对新插入生效）
    cur.execute('''
CREATE UNIQUE INDEX IF NOT EXISTS idx_tick_unique
ON tick_trade(code, trade_date, time_key, price, vol, buyorsell);
''')
    cur.execute("PRAGMA journal_mode=WAL;")
    conn.commit()
    conn.close()


def load_tail_from_db_tick(conn, raw_code: str, trade_date: str):
    cur = conn.cursor()
    cur.execute(f'''
        SELECT time_key, price, vol, buyorsell
        FROM {TABLE_NAME}
        WHERE code=? AND trade_date=?
        ORDER BY id DESC LIMIT ?
    ''', (raw_code, trade_date, MAX_MEM_TICK))
    rows = cur.fetchall()
    if not rows:
        return [], None
    rows.reverse()
    tick_list = []
    for r in rows:
        tick_list.append({
            "time": r[0],
            "price": r[1],
            "vol": r[2],
            "buyorsell": r[3]
        })
    last_minute = tick_list[-1]["time"]
    return tick_list, last_minute


def batch_insert_ticks_tick(conn, raw_code: str, trade_date: str, tick_list):
    if not tick_list:
        return 0
    cur = conn.cursor()
    cur.execute("BEGIN;")
    inserted = 0
    for t in tick_list:
        cur.execute(f'''
            INSERT OR IGNORE INTO {TABLE_NAME}(code,trade_date,time_key,price,vol,buyorsell)
            VALUES (?,?,?,?,?,?)
        ''', (raw_code, trade_date, t["time"], t["price"], t["vol"], t["buyorsell"]))
        inserted += cur.rowcount if cur.rowcount > 0 else 0
    cur.execute("COMMIT;")
    return inserted


def find_overlap_pos(new_batch: list, old_tail: list):
    MATCH_TAIL = 20
    if not old_tail:
        return -1
    match_fragment = old_tail[-MATCH_TAIL:]
    L = len(match_fragment)
    if L == 0:
        return -1
    if len(new_batch) < L:
        return -1
    frag_fp = [(t["time"], t["price"], t["vol"], t["buyorsell"]) for t in match_fragment]
    new_fp = [(t["time"], t["price"], t["vol"], t["buyorsell"]) for t in new_batch]
    anchor_time = old_tail[-1]["time"]
    candidate_indexes = []
    for idx in range(len(new_fp)):
        if new_fp[idx][0] == anchor_time:
            candidate_indexes.append(idx)
    found_pos = -1
    if candidate_indexes:
        for idx in reversed(candidate_indexes):
            start_i = idx - L + 1
            if start_i < 0:
                continue
            if new_fp[start_i: start_i + L] == frag_fp:
                found_pos = start_i + L - 1
                return found_pos
    max_scan_start = len(new_fp) - L
    for i in range(max_scan_start, -1, -1):
        if new_fp[i:i+L] == frag_fp:
            found_pos = i + L - 1
            return found_pos
    return -1


def _sock_alive(entry) -> bool:
    """真实探测底层 socket 是否还活着。
    pytdx 某些路径会清空 _sock,清空即视为不可用,触发重建。"""
    if entry is None:
        return False
    s = getattr(entry["api"], "_sock", None)
    if s is None:
        return False
    try:
        s.setblocking(False)
        try:
            data = s.recv(1, _socket.MSG_PEEK)
            if data == b"":
                return False
        except BlockingIOError:
            pass
        except _socket.timeout:
            pass
        except OSError:
            return False
        finally:
            try:
                s.setblocking(True)
            except Exception:
                return False
        return True
    except Exception:
        return False


def tick_collect_worker(watch_list):
    """子线程：分笔tick采集，每个股票独立TdxHq_API长连接实例，保存在内存，异常才重连"""
    print("【tick采集线程】已启动\n")
    import sqlite3

    # key: pure_code, value: {"api":TdxHq_API实例, "host":str, "port":int}
    per_stock_api_pool = {}

    def create_stock_api():
        """创建全新TdxHq_API对象，遍历服务器尝试连接，成功返回(api,host,port)，失败返回None"""
        new_api = HttpQuoteAPI()
        for host, port in SERVER_LIST:
            if thread_exit_event.is_set():
                break
            try:
                ok = new_api.connect(host, port)
                if ok:
                    if hasattr(new_api, "_sock") and new_api._sock is not None:
                        new_api._sock.settimeout(SOCKET_TIMEOUT)
                    print(f"【tick线程】新建连接成功 {host}:{port}")
                    return new_api, host, port
            except Exception:
                pass
            time.sleep(0.2)
        try:
            new_api.close()
        except Exception:
            pass
        print("【tick线程】新建连接全部服务器失败")
        return None

    def get_or_rebuild_stock_conn(pure_code: str):
        """获取该股票的长连接。新增真实存活探测:死连接一律销毁重建。"""
        entry = per_stock_api_pool.get(pure_code)
        if entry is not None and _sock_alive(entry):
            return entry
        if entry is not None:
            print(f"【tick线程】{pure_code} 池内连接已被探测为失效，销毁重建")
            try:
                entry["api"].close()
            except Exception:
                pass
            per_stock_api_pool.pop(pure_code, None)

        conn_ret = create_stock_api()
        if conn_ret is None:
            return None
        new_api, host, port = conn_ret
        per_stock_api_pool[pure_code] = {
            "api": new_api,
            "host": host,
            "port": port,
        }
        return per_stock_api_pool[pure_code]

    def destroy_stock_conn(pure_code: str, reason: str):
        entry = per_stock_api_pool.pop(pure_code, None)
        if entry is not None:
            try:
                entry["api"].close()
            except Exception:
                pass
            print(f"【tick线程】{pure_code} 连接已销毁，原因：{reason}")

    def fetch_tick_batch(tick_api, market, pure_code, count):
        """单次拉取，返回 list_or_None。
        统一把 time 归一化为 'HH:MM'，从源头消除带秒/不带秒的差异。"""
        raw = tick_api.get_transaction_data(market, pure_code, 0, count)
        if not raw:
            return None
        result = []
        for t in raw:
            tm = t.get("time", "")
            p = _parse_hhmm(tm)
            if p is not None:
                t = dict(t)
                # 东财逐笔带秒：保留秒，否则唯一索引会把同分钟同价同量的多笔成交吞掉
                t["time"] = tm.strip() if tm.count(":") >= 2 else f"{p[0]:02d}:{p[1]:02d}"
            result.append(t)
        return result

    def fetch_backfill_paged(tick_api, market, pure_code, old_tail, first_batch):
        """分页回补:first_batch 是最近一批(可能已达 API_MAX_COUNT)。
        从 first_batch 中找出与 old_tail 的重叠点,若 first_batch 里没找到重叠,
        则继续向前分页拉取,直到找到重叠或达到页数上限。
        返回 (increment_list, overlap_found:bool)。"""
        MAX_PAGES = 8
        collected_pages = [first_batch]
        pos = find_overlap_pos(first_batch, old_tail)
        if pos != -1:
            return first_batch[pos+1:], True

        for _ in range(MAX_PAGES):
            if thread_exit_event.is_set():
                break
            page = fetch_tick_batch(tick_api, market, pure_code, PAGE_FETCH_SIZE)
            if page is None:
                break
            collected_pages.insert(0, page)
            merged = []
            for p in collected_pages:
                merged.extend(p)
            pos = find_overlap_pos(merged, old_tail)
            if pos != -1:
                return merged[pos+1:], True
            if page[-1]["time"] <= old_tail[-1]["time"]:
                break
            time.sleep(0.2)

        merged = []
        for p in collected_pages:
            merged.extend(p)
        return merged, False

    init_db_tick()
    db_conn = sqlite3.connect(DB_FILE)
    db_conn.execute("PRAGMA journal_mode=WAL;")
    stock_state = {}
    today_date = get_today_trade_date()
    for market, pure_code, raw_code in watch_list:
        mem, last_tm = load_tail_from_db_tick(db_conn, raw_code, today_date)
        stock_state[pure_code] = {
            "market": market,
            "pure_code": pure_code,
            "raw_code": raw_code,
            "memory_ticks": mem,
            "last_got_minute": last_tm,
            "empty_streak": 0,
            "last_success_ts": time.time() if mem else 0,
            "fail_backoff_until": 0.0,
        }
    print("【tick采集线程】已从数据库加载各股票尾部tick到内存")

    # 构建 tick 采集白名单
    tick_watch_set = set(TICK_WATCH_CODES)
    print(f"【tick采集线程】tick采集白名单：{sorted(tick_watch_set)}")

    if allow_preload_today_tick():
        print("\n【tick采集线程】对DB无今日tick标的执行启动预全量拉取(当前09:30~24:00，允许预拉)")
        for pure_code, st in stock_state.items():
            if thread_exit_event.is_set():
                break
            if pure_code not in tick_watch_set:
                continue
            market = st["market"]
            raw_code = st["raw_code"]
            memory_ticks = st["memory_ticks"]
            last_got_minute = st["last_got_minute"]
            if last_got_minute is not None:
                continue
            print(f"【tick预拉取】{raw_code}数据库无今日tick，执行初始化全量拉取")
            try:
                conn_entry = get_or_rebuild_stock_conn(pure_code)
                if conn_entry is None:
                    print(f"【tick预拉取】{raw_code}获取连接失败，跳过本次预拉，交给主循环处理")
                    time.sleep(0.5)
                    continue
                tick_api = conn_entry["api"]
                batch_raw = fetch_tick_batch(tick_api, market, pure_code, API_MAX_COUNT)
                if batch_raw is None:
                    print(f"【tick预拉取】{raw_code}预拉返回空，标记一次空返回")
                    st["empty_streak"] += 1
                    if st["empty_streak"] >= EMPTY_STREAK_THRESHOLD:
                        destroy_stock_conn(pure_code, "预拉取连续空返回")
                        st["empty_streak"] = 0
                    continue
                new_batch = batch_raw
                increment = new_batch
                valid_inc = []
                dropped = []
                for t in increment:
                    tm = t.get("time", "")
                    s = get_session(tm)
                    if s is not None:
                        valid_inc.append(t)
                    elif len(dropped) < 3:
                        dropped.append(tm)
                increment = valid_inc
                if dropped and not increment:
                    print(f"【tick预拉取】{raw_code} 增量全部被session过滤，time样例={dropped}")
                if increment:
                    cnt = batch_insert_ticks_tick(db_conn, raw_code, today_date, increment)
                    print(f"【tick预拉取】{raw_code}预拉写入 {cnt} 条tick")
                    memory_ticks.extend(increment)
                    if len(memory_ticks) > MAX_MEM_TICK:
                        memory_ticks = memory_ticks[-MAX_MEM_TICK:]
                latest_tick = new_batch[-1]
                st["last_got_minute"] = latest_tick["time"]
                st["memory_ticks"] = memory_ticks
                st["empty_streak"] = 0
                st["last_success_ts"] = time.time()
                time.sleep(0.3)
            except Exception as e:
                print(f"【tick预拉取】{raw_code}预拉异常:{e}，销毁连接，交给主循环")
                import traceback
                traceback.print_exc()
                destroy_stock_conn(pure_code, f"预拉取异常:{e}")
                time.sleep(0.5)
    else:
        print("\n【tick采集线程】当前时间00:00‑09:29，禁止预拉今日tick，避免写入昨日历史数据；等待开盘后主循环自动采集")

    print("\n【tick采集线程】初始化阶段完成，进入主采集循环")

    while not thread_exit_event.is_set():
        try:
            now_hhmm = datetime.now().strftime("%H:%M")
            trade_time = is_trade_time()
            if not trade_time:
                print(f"【tick采集线程】{now_hhmm} 非交易时间，休眠30s")
                time.sleep(30.0)
                continue

            # ============ 看门狗:长时间无成功的标的强制重建连接 ============
            now_ts = time.time()
            for pc, st in stock_state.items():
                if pc not in tick_watch_set:
                    continue
                if st.get("last_success_ts", 0) > 0 and \
                        now_ts - st["last_success_ts"] > WATCHDOG_IDLE_SECONDS:
                    if pc in per_stock_api_pool:
                        destroy_stock_conn(pc, f"看门狗{WATCHDOG_IDLE_SECONDS}s无成功")
                    st["last_success_ts"] = now_ts
                    st["empty_streak"] = 0
                    st["fail_backoff_until"] = now_ts + 2.0
            # ================================================================

            for pure_code, st in stock_state.items():
                if thread_exit_event.is_set():
                    break
                try:
                    if pure_code not in tick_watch_set:
                        continue
                    if now_ts < st.get("fail_backoff_until", 0):
                        continue

                    market = st["market"]
                    raw_code = st["raw_code"]
                    memory_ticks = st["memory_ticks"]
                    last_got_minute = st["last_got_minute"]

                    conn_entry = get_or_rebuild_stock_conn(pure_code)
                    if conn_entry is None:
                        print(f"【tick采集】{raw_code}无法获取连接，退避2s")
                        st["fail_backoff_until"] = time.time() + 2.0
                        continue
                    tick_api = conn_entry["api"]

                    if last_got_minute is None:
                        fetch_count = API_MAX_COUNT
                    else:
                        sess_last = get_session(last_got_minute)
                        sess_now = get_session(now_hhmm)
                        if sess_last != sess_now:
                            fetch_count = API_MIN_COUNT
                        else:
                            now_total = hhmm_to_total_min(now_hhmm)
                            last_total = hhmm_to_total_min(last_got_minute)
                            delta_min = max(0, now_total - last_total)
                            need = delta_min * PER_MINUTE_MAX
                            fetch_count = max(API_MIN_COUNT, min(need, API_MAX_COUNT))

                    batch_raw = fetch_tick_batch(tick_api, market, pure_code, fetch_count)

                    if batch_raw is None:
                        st["empty_streak"] += 1
                        print(f"【tick采集】{raw_code} 空返回，连续 {st['empty_streak']} 次")
                        if st["empty_streak"] >= EMPTY_STREAK_THRESHOLD:
                            destroy_stock_conn(pure_code, "连续空返回熔断")
                            st["empty_streak"] = 0
                            st["fail_backoff_until"] = time.time() + 1.0
                        continue
                    st["empty_streak"] = 0

                    new_batch = batch_raw
                    old_tail = memory_ticks.copy() if memory_ticks else []

                    if len(new_batch) >= API_MAX_COUNT * 0.95 and old_tail:
                        print(f"⚠️【tick采集】{raw_code} 批次接近上限({len(new_batch)})，启动分页回补")
                        increment, overlap_found = fetch_backfill_paged(
                            tick_api, market, pure_code, old_tail, new_batch
                        )
                        if not overlap_found:
                            print(f"🚨【tick采集】{raw_code} 分页回补仍未找到重叠点，"
                                  f"本批 {len(increment)} 条按全量写入(不丢数据)")
                        st["last_got_minute"] = new_batch[-1]["time"]
                    else:
                        pos = find_overlap_pos(new_batch, old_tail)
                        if pos == -1:
                            increment = new_batch
                        else:
                            increment = new_batch[pos+1:]

                        warn_threshold = int(API_MAX_COUNT * 0.8)
                        if old_tail and pos != -1 and len(increment) >= warn_threshold:
                            print(f"🚨【tick采集】{raw_code} 增量异常过大({len(increment)})，"
                                  f"但已找到重叠点，保留并销毁连接以防脏流")
                            destroy_stock_conn(pure_code, "增量异常过大")
                        st["last_got_minute"] = new_batch[-1]["time"]

                    valid_inc = []
                    dropped = []
                    for t in increment:
                        tm = t.get("time", "")
                        s = get_session(tm)
                        if s is not None:
                            valid_inc.append(t)
                        elif len(dropped) < 3:
                            dropped.append(tm)
                    increment = valid_inc

                    if increment:
                        cnt = batch_insert_ticks_tick(db_conn, raw_code, today_date, increment)
                        if cnt > 0:
                            print(f"【tick采集】{raw_code} 本轮写入 {cnt} 条tick")
                        else:
                            print(f"【tick采集】{raw_code} 本轮增量 {len(increment)} 条，全部为DB已存在(去重后0新增)")
                        memory_ticks.extend(increment)
                        if len(memory_ticks) > MAX_MEM_TICK:
                            memory_ticks = memory_ticks[-MAX_MEM_TICK:]
                        st["last_success_ts"] = time.time()
                    else:
                        latest_t = new_batch[-1].get("time") if new_batch else "N/A"
                        print(f"【tick采集】{raw_code} 本轮增量经session过滤后为空，"
                              f"原始={len(new_batch)}，最新time={latest_t}，被过滤time样例={dropped}")
                    st["memory_ticks"] = memory_ticks
                    time.sleep(0.3)

                except Exception as e:
                    print(f"【tick采集线程】单只股票 {st['raw_code']} 获取异常，销毁该标的连接，下一轮自动重建：{e}")
                    import traceback
                    traceback.print_exc()
                    destroy_stock_conn(pure_code, f"采集异常:{e}")
                    st["fail_backoff_until"] = time.time() + 1.0
                    continue
        except Exception as e:
            print(f"【tick采集线程】外层大循环异常 {e}")
            import traceback
            traceback.print_exc()
            time.sleep(3)

    # 线程退出，关闭全部连接
    print("【tick采集线程】收到退出信号，关闭全部标的连接")
    for k, entry in list(per_stock_api_pool.items()):
        try:
            entry["api"].close()
        except Exception:
            pass
    db_conn.close()
    print("【tick采集线程】线程结束")


def load_watch_list_from_ini():
    import sys
    if hasattr(sys, '_MEIPASS'):
        exe_full_path = sys.executable
        app_path = os.path.dirname(os.path.abspath(exe_full_path))
    else:
        app_path = os.path.dirname(os.path.abspath(__file__))
    ini_path = os.path.join(app_path, "Stock.ini")
    if not os.path.exists(ini_path):
        print(f"❌找不到配置文件：{ini_path}")
        raise FileNotFoundError("Stock.ini不存在，请放置在exe同目录")
    cfg = configparser.ConfigParser()
    with open(ini_path, "r", encoding="utf-8-sig") as fp:
        content = fp.read()
        cfg.read_string(content)
    raw_str = cfg.get("config", "stock_code")
    raw_items = [s.strip().replace('"', '') for s in raw_str.split(",")]
    watch = []
    for item in raw_items:
        if not item:
            continue
        if item.startswith("sh"):
            market = 1
            pure_code = item[2:]
            watch.append((market, pure_code, item))
        elif item.startswith("sz"):
            market = 0
            pure_code = item[2:]
            watch.append((market, pure_code, item))
        elif item.startswith("rt_hk"):
            print(f"⚠️跳过港股标的 {item}")
        else:
            print(f"⚠️无法识别市场前缀，跳过:{item}")
    print(f"\n✅成功加载沪深标的总数：{len(watch)}")
    for m, c, raw in watch:
        print(f"   market={m}, pure={c}, raw={raw}")
    return watch


def load_stock_name_cache(watch):
    global code2name, name_cache_loaded
    if name_cache_loaded:
        print("ℹ️股票名称缓存已加载，跳过新浪接口请求")
        return
    code2name.clear()
    print("\n🔍首次加载股票名称信息（新浪接口）...")
    req_list = []
    map_prefix = {}
    for market, pure_code, raw_code in watch:
        prefix = "sz" if market == 0 else "sh"
        key = f"{prefix}{pure_code}"
        req_list.append(key)
        map_prefix[pure_code] = key
    try:
        url = f"http://hq.sinajs.cn/list={','.join(req_list)}"
        headers = {"Referer": "https://finance.sina.com.cn/"}
        resp = requests.get(url, headers=headers, timeout=8)
        resp.encoding = "gbk"
        text = resp.text
        name_map = {}
        lines = text.strip().splitlines()
        for line in lines:
            if "hq_str_" not in line or '="' not in line:
                continue
            code_key = line.split("=")[0].replace("var hq_str_", "")
            data_part = line.split('"')[1]
            fields = data_part.split(",")
            stock_name = fields[0]
            name_map[code_key] = stock_name
        success_cnt = 0
        fail_cnt = 0
        for market, pure_code, raw_code in watch:
            pre_key = map_prefix[pure_code]
            if pre_key in name_map and name_map[pre_key].strip():
                code2name[pure_code] = name_map[pre_key]
                success_cnt += 1
                print(f"✅ {pure_code} → {code2name[pure_code]}")
            else:
                code2name[pure_code] = pure_code
                fail_cnt += 1
                print(f"❌ {pure_code} 获取名称失败")
        print(f"📋名称加载完成：成功{success_cnt}个，失败{fail_cnt}\n")
    except Exception as e:
        print(f"⚠️新浪接口请求异常：{e}，全部标的名称使用代码兜底！")
        for market, pure_code, raw_code in watch:
            code2name[pure_code] = pure_code
    name_cache_loaded = True


def try_connect_next_server(watch):
    global current_server_idx, conn_start_time
    api.close()
    api_connected_event.clear()
    try_times = 0
    while try_times < len(SERVER_LIST):
        host, port = SERVER_LIST[current_server_idx]
        print(f"\n尝试连接行情服务器：{host}:{port}")
        try:
            ret = api.connect(host, port)
            if ret:
                if hasattr(api, "_sock") and api._sock is not None:
                    api._sock.settimeout(SOCKET_TIMEOUT)
                print(f"✅ 连接成功 {host}:{port}")
                conn_start_time = time.time()
                load_stock_name_cache(watch)
                api_connected_event.set()
                return True
        except Exception as e:
            print(f"❌连接失败 {host}:{port} , err:{e}")
        current_server_idx = (current_server_idx + 1) % len(SERVER_LIST)
        try_times += 1
        time.sleep(0.3)
    print("❌所有服务器全部连接失败，等待10s后重试")
    time.sleep(10)
    return False


if __name__ == "__main__":
    watch_list = load_watch_list_from_ini()
    if len(watch_list) == 0:
        print("❌没有有效的沪深标的，程序退出")
        exit(1)
    tick_thread = threading.Thread(target=tick_collect_worker, args=(watch_list,), daemon=True)
    tick_thread.start()
    try_connect_next_server(watch_list)
    while True:
        try:
            if not is_trade_time():
                now_hhmm = datetime.now().strftime("%H:%M")
                print(f"【主线程】{now_hhmm} 非交易时间，休眠{REFRESH_INTERVAL_IDLE}s")
                time.sleep(REFRESH_INTERVAL_IDLE)
                continue
            now = time.time()
            if now - conn_start_time > MAX_CONN_SECONDS:
                print(f"\n⏱连接已超过{MAX_CONN_SECONDS}秒，主动重建连接刷新通道")
                quote_cache.clear()
                low_data_count = 0
                api.close()
                api_connected_event.clear()
                time.sleep(0.5)
                try_connect_next_server(watch_list)
                continue
            temp_result_map = {}
            success_codes = []
            fail_codes = []
            query_list = [(m, pc) for m, pc, raw in watch_list]
            ret_list = api.get_security_quotes(query_list)
            if ret_list and len(ret_list) > 0:
                for data in ret_list:
                    pure_code = data["code"]
                    quote_cache[pure_code] = data
                    temp_result_map[pure_code] = data
                    success_codes.append(pure_code)
            for market, pure_code, raw_code in watch_list:
                if pure_code not in temp_result_map:
                    fail_codes.append(pure_code)
                    if pure_code in quote_cache:
                        temp_result_map[pure_code] = quote_cache[pure_code]
            print(f"本次成功联网获取标的:{len(success_codes)} 联网失败:{len(fail_codes)}")
            if len(fail_codes) > 0:
                print(f"联网查询失败代码列表：{fail_codes}")
            all_data = []
            for market, pure_code, raw_code in watch_list:
                if pure_code in temp_result_map:
                    all_data.append((raw_code, temp_result_map[pure_code]))
            if len(success_codes) < MIN_VALID_COUNT:
                low_data_count += 1
                print(f"⚠️有效返回标的过少，累计异常轮次：{low_data_count}/{LOW_DATA_THRESHOLD}")
            else:
                low_data_count = 0
            if low_data_count >= LOW_DATA_THRESHOLD:
                print("🚨连续2轮获取标的数量不足，主动切换服务器！")
                low_data_count = 0
                quote_cache.clear()
                api.close()
                api_connected_event.clear()
                time.sleep(0.5)
                try_connect_next_server(watch_list)
                time.sleep(REFRESH_INTERVAL_TRADE)
                continue
            if len(all_data) == 0:
                print("⚠️行情列表全部为空，无任何缓存数据")
                time.sleep(REFRESH_INTERVAL_TRADE)
                continue
            shmem = ShareMemHeader()
            ctypes.memset(ctypes.addressof(shmem), 0, single_buf_size)
            shmem.item_count = len(all_data)
            for idx, (raw_code, d) in enumerate(all_data):
                item = QuoteItem()
                item.code = raw_code.encode("utf8")
                pure_code = d["code"]
                stock_name = code2name.get(pure_code, pure_code)
                item.name = stock_name.encode("gbk", errors="ignore")
                item.price = d["price"]
                item.open = d["open"]
                item.high = d["high"]
                item.low = d["low"]
                item.pre_close = d["last_close"]
                item.bid1 = d["bid1"]
                item.bid_vol1 = d["bid_vol1"]
                item.bid2 = d["bid2"]
                item.bid_vol2 = d["bid_vol2"]
                item.bid3 = d["bid3"]
                item.bid_vol3 = d["bid_vol3"]
                item.bid4 = d["bid4"]
                item.bid_vol4 = d["bid_vol4"]
                item.bid5 = d["bid5"]
                item.bid_vol5 = d["bid_vol5"]
                item.ask1 = d["ask1"]
                item.ask_vol1 = d["ask_vol1"]
                item.ask2 = d["ask2"]
                item.ask_vol2 = d["ask_vol2"]
                item.ask3 = d["ask3"]
                item.ask_vol3 = d["ask_vol3"]
                item.ask4 = d["ask4"]
                item.ask_vol4 = d["ask_vol4"]
                item.ask5 = d["ask5"]
                item.ask_vol5 = d["ask_vol5"]
                item.vol = d["vol"]
                item.amount = d["amount"]
                item.inner_vol = d["s_vol"]
                item.outer_vol = d["b_vol"]
                item.cur_vol = d["cur_vol"]
                shmem.items[idx] = item
            seq += 1
            shmem.seq = seq
            current_bin = ctypes.string_at(ctypes.addressof(shmem), single_buf_size)
            if current_bin == last_buf_snapshot:
                print("ℹ️行情数据无变化，跳过写入共享内存")
                time.sleep(REFRESH_INTERVAL_TRADE)
                continue
            last_buf_snapshot = current_bin
            buf_offset = active_write_buf * single_buf_size
            mm.seek(buf_offset)
            mm.write(current_bin)
            if active_write_buf == 0:
                win32event.SetEvent(h_event_a)
                print(f"✅写入缓冲A，发送EventA通知MFC，seq={seq}")
            else:
                win32event.SetEvent(h_event_b)
                print(f"✅写入缓冲B，发送EventB通知MFC，seq={seq}")
            active_write_buf = 1 - active_write_buf
            for idx in range(shmem.item_count):
                it = shmem.items[idx]
                print(f"{it.code.decode()},{it.price},{it.bid_vol1}")
            print()
            time.sleep(REFRESH_INTERVAL_TRADE)
        except Exception as e:
            print("❌查询异常，准备切换服务器:", e)
            import traceback
            traceback.print_exc()
            quote_cache.clear()
            low_data_count = 0
            api.close()
            api_connected_event.clear()
            time.sleep(0.5)
            try_connect_next_server(watch_list)
#（注：内容由AI生成）