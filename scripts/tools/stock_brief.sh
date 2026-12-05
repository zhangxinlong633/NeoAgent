#!/usr/bin/env bash
# neo stock_brief：查 A 股指数或单只股票的最近公开报价。不预测下一交易日。
# 能力：capabilities/local/stock_brief.json5
set -euo pipefail
exec python3 - <<'PY'
import json, os, re, subprocess, sys, urllib.parse
from datetime import datetime, timedelta

raw = os.environ.get("NEO_TOOL_ARGS") or "{}"
try:
    obj = json.loads(raw)
except json.JSONDecodeError:
    print("ERROR: bad NEO_TOOL_ARGS JSON", file=sys.stderr)
    sys.exit(2)

symbol = ""
if isinstance(obj, dict) and isinstance(obj.get("symbol"), str):
    symbol = obj["symbol"].strip()
if len(symbol) > 32:
    print("ERROR: symbol too long", file=sys.stderr)
    sys.exit(2)
if symbol and not re.fullmatch(r"[0-9A-Za-z\u3400-\u9fff]{1,16}", symbol):
    print("ERROR: invalid symbol", file=sys.stderr)
    sys.exit(2)

# 东财 secid：上交所 1. 深交所 0.
NAMED = {
    "上证": "1.000001",
    "上证指数": "1.000001",
    "深证": "0.399001",
    "深证成指": "0.399001",
    "创业板": "0.399006",
    "创业板指": "0.399006",
}

def to_secid(text):
    if text in NAMED:
        return NAMED[text]
    if re.fullmatch(r"\d{6}", text):
        market = "1" if text.startswith(("5", "6", "9")) else "0"
        return market + "." + text
    return None

US = {
    "nasdaq": "usIXIC",
    "nasdqa": "usIXIC",
    "ixic": "usIXIC",
    "纳斯达克": "usIXIC",
    "道琼斯": "usDJI",
    "dow": "usDJI",
    "标普": "usINX",
    "标普500": "usINX",
    "spx": "usINX",
    "美股": "usIXIC,usDJI,usINX",
}

def curl_text(url):
    curl = "/usr/bin/curl" if os.path.isfile("/usr/bin/curl") else "curl"
    try:
        r = subprocess.run([curl, "-fsSL", "--max-time", "15", url], capture_output=True, timeout=20)
    except FileNotFoundError:
        print("ERROR: curl not found", file=sys.stderr)
        sys.exit(2)
    except subprocess.TimeoutExpired:
        print("ERROR: quote request timed out", file=sys.stderr)
        sys.exit(2)
    if r.returncode != 0 or not r.stdout:
        print("ERROR: quote request failed", file=sys.stderr)
        sys.exit(2)
    for enc in ("utf-8", "gbk"):
        try:
            return r.stdout.decode(enc)
        except UnicodeDecodeError:
            continue
    return r.stdout.decode("utf-8", "replace")

def print_header():
    today = datetime.now()
    tomorrow = today + timedelta(days=1)
    week = "一二三四五六日"
    print("最近公开行情（不是对明天价格的预测）")
    print("今天 %s 周%s；明天 %s 周%s。" % (
        today.strftime("%Y-%m-%d"), week[today.weekday()],
        tomorrow.strftime("%Y-%m-%d"), week[tomorrow.weekday()],
    ))

us_key = symbol.lower() if symbol.isascii() else symbol
if us_key in US or symbol in US:
    codes = US.get(us_key) or US[symbol]
    text = curl_text("https://qt.gtimg.cn/q=" + codes)
    print_header()
    for part in text.split(";"):
        if "~" not in part:
            continue
        cols = part.split("~")
        if len(cols) < 6:
            continue
        name = cols[1]
        sym = cols[2]
        price = cols[3]
        # 日期字段后面是涨跌额、涨跌幅
        chg = pct = ""
        for i, col in enumerate(cols):
            if len(col) >= 10 and col[4] == "-" and " " in col:
                if i + 2 < len(cols):
                    chg, pct = cols[i + 1], cols[i + 2]
                break
        print("%s %s  最新 %s  涨跌 %s  涨跌幅 %s%%" % (name, sym, price, chg, pct))
    sys.exit(0)

if not symbol or symbol in ("大盘", "指数", "行情", "明天"):
    secids = ["1.000001", "0.399001", "0.399006"]
else:
    one = to_secid(symbol)
    if not one:
        print("ERROR: symbol must be 6-digit code or 上证/深证/创业板", file=sys.stderr)
        sys.exit(2)
    secids = [one]

qs = urllib.parse.urlencode({
    "fltt": "2",
    "fields": "f2,f3,f4,f12,f14",
    "secids": ",".join(secids),
})
url = "https://push2.eastmoney.com/api/qt/ulist.np/get?" + qs
curl = "/usr/bin/curl" if os.path.isfile("/usr/bin/curl") else "curl"
try:
    r = subprocess.run(
        [curl, "-fsSL", "--max-time", "15", url],
        capture_output=True, text=True, timeout=20,
    )
except FileNotFoundError:
    print("ERROR: curl not found", file=sys.stderr)
    sys.exit(2)
except subprocess.TimeoutExpired:
    print("ERROR: quote request timed out", file=sys.stderr)
    sys.exit(2)
if r.returncode != 0 or not r.stdout.strip():
    print("ERROR: quote request failed", file=sys.stderr)
    sys.exit(2)
try:
    data = json.loads(r.stdout)
except json.JSONDecodeError:
    print("ERROR: bad quote payload", file=sys.stderr)
    sys.exit(2)
diff = (((data.get("data") or {}).get("diff")) or [])
if not diff:
    print("ERROR: no quote rows", file=sys.stderr)
    sys.exit(2)

# 用本机日期说明「明天」是否可能开市。这是日历，不是预测。
today = datetime.now()
tomorrow = today + timedelta(days=1)
week = "一二三四五六日"
open_tmr = tomorrow.weekday() < 5

print("最近公开行情（不是对明天价格的预测）")
print("今天 %s 周%s；明天 %s 周%s，%s。" % (
    today.strftime("%Y-%m-%d"), week[today.weekday()],
    tomorrow.strftime("%Y-%m-%d"), week[tomorrow.weekday()],
    "A股常规开市" if open_tmr else "A股周末不开市",
))
for row in diff:
    price = row.get("f2")
    pct = row.get("f3")
    chg = row.get("f4")
    print("%s %s  最新 %s  涨跌 %s  涨跌幅 %s%%" % (
        row.get("f14") or "", row.get("f12") or "", price, chg, pct,
    ))
PY
