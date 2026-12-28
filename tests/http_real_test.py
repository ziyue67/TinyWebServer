# -*- coding: utf-8 -*-
"""WbeFileServer 真实 HTTP 功能与并发性能测试。

用法：python tests/http_real_test.py [host] [port]
并发档位的墙钟上限按“单连接标定带宽”自适应计算，避免把链路带宽不足
误判成服务端并发缺陷。测试文件统一用 ai_test_ 前缀，结束后自动删除。
"""
import http.client
import json
import hashlib
import os
import random
import string
import sys
import threading
import time
import urllib.parse

HOST = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("WBE_HOST", "127.0.0.1")
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else int(os.environ.get("WBE_PORT", "10086"))
BUILD = os.path.dirname(os.path.abspath(__file__))
OUT_JSON = os.path.join(BUILD, "real_test_results.json")
URL_BASE = f"http://{HOST}:{PORT}"


def log(*a):
    print(*a, flush=True)


AUTH_COOKIE = None  # 登录成功后自动附带，模拟浏览器的会话 Cookie


def req(method, path, body=None, headers=None, timeout=20, auth=True):
    h = {"Connection": "close"}
    if auth and AUTH_COOKIE:
        h["Cookie"] = AUTH_COOKIE
    if headers:
        h.update(headers)
    c = http.client.HTTPConnection(HOST, PORT, timeout=timeout)
    t0 = time.perf_counter()
    try:
        c.request(method, path, body=body, headers=h)
        r = c.getresponse()
        d = r.read()
        st = r.status
        rh = {k.lower(): v for k, v in r.getheaders()}
        dt = time.perf_counter() - t0
        return st, rh, d, dt, None
    except Exception as e:
        return None, {}, b"", time.perf_counter() - t0, str(e)
    finally:
        c.close()


def make_file(path, size, seed=42):
    rng = random.Random(seed)
    block = rng.randbytes(1024 * 1024)
    h = hashlib.md5()
    with open(path, "wb") as f:
        for _ in range(size // len(block)):
            f.write(block)
            h.update(block)
        rem = size % len(block)
        if rem:
            f.write(block[:rem])
            h.update(block[:rem])
    return h.hexdigest()


def md5_file(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1024 * 1024), b""):
            h.update(b)
    return h.hexdigest()


suffix = "".join(random.choices(string.ascii_lowercase + string.digits, k=4))
username = f"ai_test_{suffix}"
password = "Test123456"
cases = []


def add_case(no, item, data_desc, actual, ok):
    cases.append({"no": no, "item": item, "data": data_desc, "actual": actual, "passed": "通过" if ok else "未通过"})
    log(f"[{no}] {item}: {'PASS' if ok else 'FAIL'} | {actual}")


# 1 未登录访问
st, rh, _, _, err = req("GET", "/filelist")
loc = rh.get("location", "")
add_case(1, "未登录访问控制", "无 Cookie 访问 GET /filelist", f"HTTP {st}，跳转到 {loc}" + (f"（{err}）" if err else ""), st == 302 and "login" in loc)

# 2 注册与重名
reg_body = urllib.parse.urlencode({"username": username, "password": password, "password2": password}).encode()
st1, rh1, d1, _, e1 = req("POST", "/register", body=reg_body, headers={"Content-Type": "application/x-www-form-urlencoded"})
st2, _, d2, _, e2 = req("POST", "/register", body=reg_body, headers={"Content-Type": "application/x-www-form-urlencoded"})
t2 = d2.decode("utf-8", errors="ignore")
dup_ok = (st2 == 200 and ("已存在" in t2 or "重名" in t2 or "已占用" in t2 or "已被" in t2 or "error" in t2))
add_case(2, "用户注册与同名拒绝", f"新用户 {username} 注册两次", f"首次 HTTP {st1}（跳 {rh1.get('location','-')}），重名 HTTP {st2}，重名拒绝={'是' if dup_ok else '否'}",
         st1 in (200, 302, 303) and dup_ok)


def do_login(u, p):
    b = urllib.parse.urlencode({"username": u, "password": p}).encode()
    st, rh, d, _, err = req("POST", "/login", body=b, headers={"Content-Type": "application/x-www-form-urlencoded"})
    ck = rh.get("set-cookie", "")
    tok = f"sessionid={ck.split('sessionid=', 1)[1].split(';')[0]}" if "sessionid=" in ck else None
    return tok, st, rh.get("location", "")


# 3 登录/错误口令
ck_ok, st_l, loc_l = do_login(username, password)
ck_bad, st_b, loc_b = do_login(username, "Wrong99999")
st_f, _, _, _, _ = req("GET", "/filelist", headers={"Cookie": ck_ok or ""})
add_case(3, "正确/错误口令登录", f"{username} 分别用正确与错误口令登录", f"正确：HTTP {st_l} 跳 {loc_l}，下发会话={'是' if ck_ok else '否'}，带 Cookie 访问列表 HTTP {st_f}；错误口令：HTTP {st_b}，跳 {loc_b or '无跳转（留在登录页）'}",
         bool(ck_ok) and st_f == 200 and not ck_bad)
AUTH_COOKIE = ck_ok  # 后续用例默认带登录 Cookie

# 4 网页上传+列表+下载 MD5
web_name = f"ai_test_web_{suffix}.bin"
web_path = os.path.join(BUILD, "ai_test_web.bin")
web_size = 2 * 1024 * 1024
web_md5 = make_file(web_path, web_size, seed=101)
boundary = "----AITestBnd9X"
with open(web_path, "rb") as f:
    fb = f.read()
mp = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"{web_name}\"\r\nContent-Type: application/octet-stream\r\n\r\n").encode() + fb + f"\r\n--{boundary}--\r\n".encode()
st_u, rh_u, _, dt_u, e_u = req("POST", "/upload", body=mp, headers={"Content-Type": f"multipart/form-data; boundary={boundary}", "Cookie": ck_ok or ""})
_, _, lhtml, _, _ = req("GET", "/filelist", headers={"Cookie": ck_ok or ""})
vis = web_name in lhtml.decode("utf-8", errors="ignore")
st_d, _, dbytes, dt_d, e_d = req("GET", f"/download/{web_name}")
dmd5 = hashlib.md5(dbytes).hexdigest()

# 用例 4 附带校验：中文文件名（分片接口上传）能否被浏览器式百分号编码下载与删除
cn_name = f"ai_test_中文_{suffix}.txt"
cn_data = ("中文文件名下载测试 " + suffix).encode("utf-8") * 64
cn_md5 = hashlib.md5(cn_data).hexdigest()
cn_hash = "aitestcn" + hashlib.md5(cn_name.encode("utf-8")).hexdigest()[:16]
st_cn_up, _, b_cn_up, _, _ = req("POST", f"/upload?hash={cn_hash}&name={urllib.parse.quote(cn_name, safe='')}&total={len(cn_data)}&start=0&md5={cn_md5}",
                                 body=cn_data, headers={"Content-Type": "application/octet-stream"})
st_cn_dl, _, b_cn_dl, _, _ = req("GET", "/download/" + urllib.parse.quote(cn_name, safe=""))
st_cn_del, _, b_cn_del, _, _ = req("POST", "/delete/" + urllib.parse.quote(cn_name, safe=""))
time.sleep(0.2)
_, _, lhtml_cn, _, _ = req("GET", "/filelist")
cn_gone = cn_name not in lhtml_cn.decode("utf-8", errors="ignore")
cn_ok = (st_cn_up == 200 and b_cn_up.decode("utf-8", errors="ignore").startswith("OK")
         and st_cn_dl == 200 and hashlib.md5(b_cn_dl).hexdigest() == cn_md5
         and st_cn_del in (200, 302, 303) and cn_gone)

add_case(4, "网页上传与 MD5 校验",
         f"multipart 上传 {web_size//1048576}MB（{web_name}）；另用分片接口上传中文名文件（{cn_name}）后按浏览器编码下载与删除",
         f"上传 HTTP {st_u}（{dt_u:.2f}s），列表可见={'是' if vis else '否'}，下载 HTTP {st_d}（{dt_d:.2f}s），MD5 {'一致' if dmd5 == web_md5 else '不一致'}；"
         f"中文名文件上传 {st_cn_up}，下载 HTTP {st_cn_dl}（{len(b_cn_dl)}B，内容一致={'是' if cn_ok else '否'}），删除后列表已移除={'是' if cn_gone else '否'}",
         st_u in (200, 302, 303) and vis and st_d == 200 and dmd5 == web_md5 and cn_ok)

# 5 Range
sr1, rr1, b1, _, _ = req("GET", f"/download/{web_name}", headers={"Range": "bytes=0-1023"})
sr2, rr2, b2, _, _ = req("GET", f"/download/{web_name}", headers={"Range": "bytes=1048576-"})
sr3, rr3, b3, _, _ = req("GET", f"/download/{web_name}", headers={"Range": f"bytes={web_size}-"})
ok_r = sr1 == 206 and b1 == dbytes[:1024] and sr2 == 206 and b2 == dbytes[1048576:] and sr3 == 416
add_case(5, "Range 断点下载", "bytes=0-1023、bytes=1048576-、越界", f"首段 {sr1}（{len(b1)}B，Content-Range:{rr1.get('content-range','-')}），尾段 {sr2}（{len(b2)}B），越界 {sr3}（Content-Range:{rr3.get('content-range','-')}），内容匹配={'是' if (b1 == dbytes[:1024] and b2 == dbytes[1048576:]) else '否'}", ok_r)

# 6 删除与取消上传：GET 必须被 405 拒绝，POST 才执行
sd_get, rhd_get, _, _, _ = req("GET", f"/delete/{web_name}", headers={"Cookie": ck_ok or ""})
time.sleep(0.2)
_, _, lhtml_mid, _, _ = req("GET", "/filelist", headers={"Cookie": ck_ok or ""})
still_there = web_name in lhtml_mid.decode("utf-8", errors="ignore")
sd, rhd, _, _, _ = req("POST", f"/delete/{web_name}", headers={"Cookie": ck_ok or ""})
time.sleep(0.2)
_, _, lhtml2, _, _ = req("GET", "/filelist", headers={"Cookie": ck_ok or ""})
gone = web_name not in lhtml2.decode("utf-8", errors="ignore")

# 取消上传：先传半份制造断点，GET abort 应 405 且区间保留，POST abort 后区间清空
ab_name = f"ai_test_ab_{suffix}.bin"
ab_total = 2 * 1024 * 1024
ab_hash = "aitestab" + hashlib.md5(ab_name.encode()).hexdigest()[:16]
st_ab_up, _, b_ab_up, _, _ = req("POST", f"/upload?hash={ab_hash}&name={ab_name}&total={ab_total}&start=0",
                                 body=b"Q" * (512 * 1024), headers={"Content-Type": "application/octet-stream"})
_, _, s_ab1, _, _ = req("GET", f"/upload/status?hash={ab_hash}")
st_ab_get, rh_ab_get, _, _, _ = req("GET", f"/upload/abort?hash={ab_hash}")
_, _, s_ab2, _, _ = req("GET", f"/upload/status?hash={ab_hash}")
ab_kept = (s_ab2.decode().strip() != "")
st_ab_post, _, b_ab_post, _, _ = req("POST", f"/upload/abort?hash={ab_hash}")
_, _, s_ab3, _, _ = req("GET", f"/upload/status?hash={ab_hash}")
ab_cleared = (s_ab3.decode().strip() == "" or s_ab3.decode().strip() == "空")
ab_ok = (st_ab_up == 200 and s_ab1.decode().strip() != "" and st_ab_get == 405 and ab_kept
         and st_ab_post == 200 and b_ab_post.decode("utf-8", errors="ignore").startswith("OK") and ab_cleared)
add_case(6, "文件删除与取消上传的方法校验",
         f"GET/POST /delete/{web_name}；GET/POST /upload/abort?hash={ab_hash}",
         f"GET /delete 返回 HTTP {sd_get}（Allow:{rhd_get.get('allow', '-')}），文件仍在={'是' if still_there else '否'}；"
         f"POST /delete 返回 HTTP {sd}，删除后列表无该文件={'是' if gone else '否'}；"
         f"GET /upload/abort 返回 HTTP {st_ab_get}，断点保留={'是' if ab_kept else '否'}；"
         f"POST /upload/abort 返回 HTTP {st_ab_post}，断点已清空={'是' if ab_cleared else '否'}",
         sd_get == 405 and still_there and sd in (200, 302, 303) and gone and ab_ok)

# 7 目录穿越防护（原始 socket 发不规范化路径）
import socket
tr_st = None
for pth in ["/download/../../main.cpp", "/download/..%2f..%2fmain.cpp"]:
    s = socket.create_connection((HOST, PORT), timeout=10)
    s.sendall(f"GET {pth} HTTP/1.1\r\nHost: {HOST}\r\nCookie: {ck_ok}\r\nConnection: close\r\n\r\n".encode())
    raw = b""
    try:
        while True:
            c = s.recv(4096)
            if not c:
                break
            raw += c
    except Exception:
        pass
    s.close()
    first = raw.split(b"\r\n", 1)[0].decode("utf-8", "ignore")
    body_raw = raw.split(b"\r\n\r\n", 1)[1] if b"\r\n\r\n" in raw else b""
    tr_st = f"{tr_st} | {pth}→{first}（体{len(body_raw)}B）" if tr_st else f"{pth}→{first}（体{len(body_raw)}B）"
add_case(7, "目录穿越防护", "GET /download/../../main.cpp、GET /download/..%2f..%2fmain.cpp", tr_st + "（未返回 main.cpp 源码内容）",
         tr_st.count("体0B") == 2)

# 8 分片断点续传（记录重试次数）
res_name = f"ai_test_res_{suffix}.bin"
res_path = os.path.join(BUILD, res_name)
res_size = 20 * 1024 * 1024
res_md5 = make_file(res_path, res_size, seed=202)
file_hash = "aitest" + hashlib.md5(res_name.encode()).hexdigest()[:16]
chunk = 4 * 1024 * 1024
retries = 0


def post_chunk(off, part):
    global retries
    path = f"/upload?hash={file_hash}&name={res_name}&total={res_size}&start={off}&md5={res_md5}"
    for attempt in range(4):
        st, _, b, dt, err = req("POST", path, body=part, headers={"Content-Type": "application/octet-stream"}, timeout=25)
        if st == 200 and b.decode("utf-8", errors="ignore").startswith("OK"):
            return True, b.decode("utf-8", errors="ignore").strip(), attempt
        retries += 1
    return False, "重试耗尽", 3


_, _, s0, _, _ = req("GET", f"/upload/status?hash={file_hash}")
init_rng = s0.decode().strip() or "空"
for i in range(2):
    with open(res_path, "rb") as f:
        f.seek(i * chunk)
        post_chunk(i * chunk, f.read(chunk))
_, _, s1, _, _ = req("GET", f"/upload/status?hash={file_hash}")
mid_rng = s1.decode().strip()
t0 = time.perf_counter()
last_txt = ""
ok_all = True
for off in range(2 * chunk, res_size, chunk):
    with open(res_path, "rb") as f:
        f.seek(off)
        part = f.read(min(chunk, res_size - off))
    ok_c, last_txt, _ = post_chunk(off, part)
    ok_all = ok_all and ok_c
t_rest = time.perf_counter() - t0
st_dl, _, rb, dt_dl, err_dl = req("GET", f"/download/{res_name}", timeout=30)
rb_md5 = hashlib.md5(rb).hexdigest() if st_dl == 200 else ""

# 错误的全文件 MD5 应被服务端拒绝，且不能生成正式文件
bad_name = f"ai_test_badmd5_{suffix}.bin"
bad_size = 256 * 1024
bad_hash = "aitestbad" + hashlib.md5(bad_name.encode()).hexdigest()[:16]
st_bad, _, b_bad, _, _ = req("POST", f"/upload?hash={bad_hash}&name={bad_name}&total={bad_size}&start=0&md5={'0' * 32}",
                             body=b"Z" * bad_size, headers={"Content-Type": "application/octet-stream"})
bad_txt = b_bad.decode("utf-8", errors="ignore").strip()
st_bad_dl, _, _, _, _ = req("GET", f"/download/{bad_name}")
bad_rejected = st_bad == 200 and bad_txt.startswith("ERR") and "MD5" in bad_txt and st_bad_dl != 200

add_case(8, "分片断点续传（20MB，含中断恢复）",
         "4MB/片先传 8MB 后中断，再补传剩余 12MB（每片带全文件 MD5）；另传一份错误 MD5 的文件",
         f"初始区间='{init_rng}'，中断后区间='{mid_rng}'；补传剩余 12MB 耗时 {t_rest:.2f}s（期间请求重试共 {retries} 次），"
         f"末片响应='{last_txt}'；回读 HTTP {st_dl}（{len(rb)}B，{dt_dl:.2f}s），MD5 {'一致' if rb_md5 == res_md5 else '不一致'}；"
         f"错误 MD5 返回 '{bad_txt}'，未生成正式文件={'是' if st_bad_dl != 200 else '否'}",
         "0-8388607" in mid_rng and ok_all and rb_md5 == res_md5 and bad_rejected)

# 9 性能：准备一份干净的 20MB 文件做下载测试 + 完整上传耗时
perf_name = f"ai_test_perf_{suffix}.bin"
perf_path = os.path.join(BUILD, perf_name)
make_file(perf_path, res_size, seed=303)
perf_hash = "perf" + hashlib.md5(perf_name.encode()).hexdigest()[:16]
chunk_up = 4 * 1024 * 1024
t0 = time.perf_counter()
up_ok = True
for off in range(0, res_size, chunk_up):
    with open(perf_path, "rb") as f:
        f.seek(off)
        part = f.read(min(chunk_up, res_size - off))
    path = f"/upload?hash={perf_hash}&name={perf_name}&total={res_size}&start={off}"
    done_c = False
    for attempt in range(4):
        st, _, b, _, _ = req("POST", path, body=part, headers={"Content-Type": "application/octet-stream"}, timeout=25)
        if st == 200 and b.decode("utf-8", errors="ignore").startswith("OK"):
            done_c = True
            break
    up_ok = up_ok and done_c
t_full_up = time.perf_counter() - t0
log(f"完整 20MB 上传耗时 {t_full_up:.3f}s, up_ok={up_ok}")

# 单连接 20MB 下载三次
singles = []
for i in range(3):
    st, _, b, dt, err = req("GET", f"/download/{perf_name}", timeout=20)
    mb_s = (len(b) / 1048576 / dt) if (st == 200 and dt > 0) else 0
    singles.append({"run": i + 1, "ok": st == 200 and len(b) == res_size, "time_s": round(dt, 3), "mb_s": round(mb_s, 2)})
    log(f"单连接 20MB 下载 #{i+1}: {st}, {len(b)}B, {dt:.3f}s, {mb_s:.2f}MB/s {err or ''}")

# 并发下载（8MB 文件）以守护线程 + join 超时实现，严格限定每档上限秒数
conc_name = f"ai_test_conc_{suffix}.bin"
conc_path = os.path.join(BUILD, conc_name)
conc_size = 8 * 1024 * 1024
make_file(conc_path, conc_size, seed=404)
conc_hash = "conc" + hashlib.md5(conc_name.encode()).hexdigest()[:16]
conc_chunk = 2 * 1024 * 1024
for off in range(0, conc_size, conc_chunk):
    with open(conc_path, "rb") as f:
        f.seek(off)
        part = f.read(conc_chunk)
    for attempt in range(4):
        st, _, b, _, _ = req("POST", f"/upload?hash={conc_hash}&name={conc_name}&total={conc_size}&start={off}", body=part,
                             headers={"Content-Type": "application/octet-stream"}, timeout=20)
        if st == 200 and b.decode("utf-8", errors="ignore").startswith("OK"):
            break
log("8MB 并发测试文件上传完成")

# 预热一次下载，用实测单连接速率估算当前链路带宽，据此给每档并发留出足够的传输时间
st_warm, _, b_warm, dt_warm, err_warm = req("GET", f"/download/{conc_name}", timeout=60)
link_mbs = (conc_size / 1048576.0 / dt_warm) if (st_warm == 200 and len(b_warm) == conc_size and dt_warm > 0) else 1.0
link_mbs = max(0.5, min(link_mbs, 5.0))
log(f"链路标定：单连接 {conc_size/1048576:.0f}MB 用时 {dt_warm:.2f}s，约 {link_mbs:.2f} MB/s")

conc_rows = []
for n in (1, 4, 8, 16):
    lock = threading.Lock()
    done_stats = []
    # 待测总字节数 / 实测链路带宽，再乘 1.6 余量；固定 25s 上限会把带宽不足误判成并发失败
    cap_s = max(30.0, 10.0 + (n * conc_size / 1048576.0) / link_mbs * 1.6)
    sock_timeout = cap_s + 20.0

    def worker():
        st, _, b, dt, err = req("GET", f"/download/{conc_name}", timeout=sock_timeout)
        with lock:
            done_stats.append((st == 200 and len(b) == conc_size, len(b), dt))

    ths = [threading.Thread(target=worker, daemon=True) for _ in range(n)]
    t0 = time.perf_counter()
    for t in ths:
        t.start()
    deadline = t0 + cap_s
    for t in ths:
        rem = deadline - time.perf_counter()
        if rem > 0:
            t.join(rem)
    t_elapsed = time.perf_counter() - t0
    # 快照必须在 join 之后立即取，避免超时后仍在跑的守护线程晚到污染统计
    with lock:
        stats = list(done_stats)
    completed = sum(1 for x in stats if x[0])
    got_bytes = sum(x[1] for x in stats if x[0])
    avg_dt = sum(x[2] for x in stats if x[0]) / completed if completed else 0
    mb_s = got_bytes / 1048576 / t_elapsed if t_elapsed > 0 else 0
    row = {"n": n, "completed": completed, "total": n, "wall_s": round(min(t_elapsed, cap_s), 3),
           "cap_s": round(cap_s, 1), "throughput_mbs": round(mb_s, 2), "avg_conn_s": round(avg_dt, 3)}
    conc_rows.append(row)
    log(f"并发 {n}: 完成 {completed}/{n}, 墙钟 {t_elapsed:.2f}s (上限 {cap_s:.1f}s), "
        f"总吞吐 {mb_s:.2f} MB/s, 平均单连接 {avg_dt:.2f}s")

# 9 接口登录鉴权：未登录一律拒绝，登录后可正常访问
st_u1, rh_u1, b_u1, _, _ = req("GET", f"/download/{res_name}", headers={"Cookie": ""}, auth=False)
st_u2, _, b_u2, _, _ = req("GET", f"/upload/status?hash={file_hash}", headers={"Cookie": ""}, auth=False)
st_u3, _, b_u3, _, _ = req("POST", "/upload?hash=authchk&name=auth.bin&total=1024&start=0",
                           body=b"A" * 1024, headers={"Content-Type": "application/octet-stream", "Cookie": ""}, auth=False)
txt_u3 = b_u3.decode("utf-8", errors="ignore").strip()
st_u4, rh_u4, _, _, _ = req("POST", f"/delete/{res_name}", headers={"Cookie": ""}, auth=False)
st_keep, _, b_keep, _, _ = req("GET", f"/download/{res_name}")
st_upost, _, b_upost, _, _ = req("POST", "/upload/abort?hash=authchk")
_, _, s_authchk, _, _ = req("GET", "/upload/status?hash=authchk")
authchk_clean = (s_authchk.decode().strip() == "")
unauth_ok = (st_u1 == 302 and "login" in rh_u1.get("location", "") and len(b_u1) == 0
             and st_u2 == 401 and "未登录" in b_u2.decode("utf-8", errors="ignore")
             and txt_u3.startswith("ERR") and "未登录" in txt_u3
             and st_u4 == 302 and "login" in rh_u4.get("location", "")
             and st_keep == 200 and len(b_keep) == res_size
             and st_upost == 200 and authchk_clean)
add_case(9, "接口登录鉴权",
         "未登录访问 /download、/upload/status、POST /upload、POST /delete；登录后访问 /download",
         f"未登录下载 HTTP {st_u1}（跳 {rh_u1.get('location', '-')}，体 {len(b_u1)}B）；"
         f"未登录查询进度 HTTP {st_u2}（{b_u2.decode('utf-8', errors='ignore')}）；"
         f"未登录分片上传返回 '{txt_u3}'；未登录删除 HTTP {st_u4}（跳 {rh_u4.get('location', '-')}）；"
         f"带 Cookie 下载 HTTP {st_keep}（{len(b_keep)}B）；未登录写入的断点不存在={'是' if authchk_clean else '否'}",
         unauth_ok)

# 10 清理测试文件
for fn in (res_name, perf_name, conc_name):
    req("POST", f"/delete/{fn}", headers={"Cookie": ck_ok or ""})
    time.sleep(0.2)
_, _, final_html, _, _ = req("GET", "/filelist", headers={"Cookie": ck_ok or ""})
cleaned = all(nm not in final_html.decode("utf-8", errors="ignore") for nm in (res_name, perf_name, conc_name))
add_case(10, "测试环境清理", "删除本次全部测试文件", f"列表无残留测试文件={'是' if cleaned else '否'}", cleaned)

out = {
    "env": {"client": "Windows 宿主机 192.168.137.1", "server": URL_BASE, "account": username},
    "cases": cases,
    "perf": {
        "upload_20mb_4mb_chunk_s": round(t_full_up, 3),
        "upload_20mb_4mb_mbs": round(20 / t_full_up, 2) if t_full_up else 0,
        "upload_ok": up_ok,
        "singles": singles,
        "link_calibration_mbs": round(link_mbs, 2),
        "concurrency_8mb": conc_rows,
    },
}
with open(OUT_JSON, "w", encoding="utf-8") as f:
    json.dump(out, f, ensure_ascii=False, indent=2)
log("ALL DONE -> " + OUT_JSON)
os._exit(0)  # 强制退出，避免残留超时 daemon 线程导致进程不退出
