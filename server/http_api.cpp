#include "http_api.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <sstream>

namespace {
std::string jsonEscape(const std::string &s) {
    std::string o;
    for (char ch : s) {
        if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
        else if (ch == '\n') o += "\\n";
        else o += ch;
    }
    return o;
}
std::unordered_map<std::string, std::string> parseQuery(const std::string &q) {
    std::unordered_map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos < q.size()) {
        const std::size_t amp = q.find('&', pos);
        const std::string part = q.substr(pos, amp == std::string::npos ? amp : amp - pos);
        const std::size_t eq = part.find('=');
        if (eq != std::string::npos)
            out[part.substr(0, eq)] = part.substr(eq + 1);
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return out;
}
std::uint64_t toU64(const std::string &s, std::uint64_t def = 0) {
    try { return std::stoull(s); } catch (...) { return def; }
}
std::string httpResponse(int code, const std::string &ctype, const std::string &body,
                         bool closeConn = true) {
    const char *reason = code == 200 ? "OK" : code == 404 ? "Not Found" : "Bad Request";
    std::ostringstream os;
    os << "HTTP/1.1 " << code << " " << reason << "\r\n"
       << "Content-Type: " << ctype << "\r\n"
       << "Content-Length: " << body.size() << "\r\n"
       << "Cache-Control: no-cache\r\n"
       << (closeConn ? "Connection: close\r\n" : "Connection: keep-alive\r\n")
       << "\r\n" << body;
    return os.str();
}
} // namespace

HttpApi::HttpApi(DeviceTable &devices, GatewayStats &gw, DbWriter &db,
                 DbStats &dbStats, WorkerPool &workers, const HttpConfig &cfg)
    : m_devices(devices), m_gw(gw), m_db(db), m_dbStats(dbStats),
      m_workers(workers), m_cfg(cfg) {}

HttpApi::~HttpApi() { stop(); }

bool HttpApi::start() {
    if (m_running.load(std::memory_order_acquire)) return false;
    m_epfd = epoll_create1(EPOLL_CLOEXEC);
    m_wakefd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    m_listenfd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (m_epfd < 0 || m_wakefd < 0 || m_listenfd < 0) return false;
    int one = 1;
    setsockopt(m_listenfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(m_cfg.port);
    if (::bind(m_listenfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        std::fprintf(stderr, "[http] bind :%u failed: %s\n", m_cfg.port, std::strerror(errno));
        return false;
    }
    if (::listen(m_listenfd, 128) < 0) return false;
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = m_listenfd;
    if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, m_listenfd, &ev) < 0) return false;
    ev.data.fd = m_wakefd;
    if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, m_wakefd, &ev) < 0) return false;

    m_running.store(true, std::memory_order_release);
    m_thread = std::thread([this] { run(); });
    return true;
}

void HttpApi::stop() {
    if (!m_running.exchange(false, std::memory_order_acq_rel)) return;
    std::uint64_t one = 1;
    ssize_t ignored = ::write(m_wakefd, &one, sizeof(one)); (void)ignored;
    if (m_thread.joinable()) m_thread.join();
    if (m_listenfd >= 0) { ::close(m_listenfd); m_listenfd = -1; }
    if (m_wakefd >= 0)   { ::close(m_wakefd); m_wakefd = -1; }
    if (m_epfd >= 0)     { ::close(m_epfd); m_epfd = -1; }
}

void HttpApi::run() {
    std::vector<epoll_event> events(128);
    while (m_running.load(std::memory_order_relaxed)) {
        const int n = epoll_wait(m_epfd, events.data(), int(events.size()), 100);
        if (n < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < n; ++i) {
            const int fd = events[i].data.fd;
            if (fd == m_wakefd) {
                std::uint64_t v;
                ssize_t ignored = ::read(m_wakefd, &v, sizeof(v)); (void)ignored;
                continue;
            }
            if (fd == m_listenfd) { acceptAll(); continue; }
            if (events[i].events & (EPOLLERR | EPOLLHUP)) { closeConn(fd); continue; }
            if (events[i].events & (EPOLLIN | EPOLLRDHUP)) {
                if (static_cast<std::size_t>(fd) >= m_conns.size() || m_conns[fd].fd < 0)
                    continue;
                Conn &c = m_conns[fd];
                char buf[8192];
                bool closed = false;
                for (;;) {
                    const ssize_t got = ::recv(fd, buf, sizeof(buf), 0);
                    if (got > 0) {
                        c.in.append(buf, static_cast<std::size_t>(got));
                        c.lastActive = nowMs();
                        if (c.in.size() > 64 * 1024) { closed = true; break; }
                        continue;
                    }
                    if (got == 0) { closed = true; break; }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    if (errno == EINTR) continue;
                    closed = true;
                    break;
                }
                if (closed) { closeConn(fd); continue; }
                if (!c.sse) handleRequest(c);
                pumpOut(c);
            }
            if (events[i].events & EPOLLOUT) {
                if (static_cast<std::size_t>(fd) < m_conns.size() && m_conns[fd].fd >= 0)
                    pumpOut(m_conns[fd]);
            }
        }
        pollSse(nowMs());
    }
}

void HttpApi::acceptAll() {
    for (;;) {
        const int fd = ::accept4(m_listenfd, nullptr, nullptr,
                                 SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            break;
        }
        if (static_cast<std::size_t>(fd) >= m_conns.size())
            m_conns.resize(static_cast<std::size_t>(fd) + 1);
        Conn &c = m_conns[fd];
        c = Conn{};
        c.fd = fd;
        c.lastActive = nowMs();
        epoll_event ev{};
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
        ev.data.fd = fd;
        if (epoll_ctl(m_epfd, EPOLL_CTL_ADD, fd, &ev) < 0) closeConn(fd);
    }
}

void HttpApi::closeConn(int fd) {
    if (static_cast<std::size_t>(fd) >= m_conns.size() || m_conns[fd].fd < 0) return;
    epoll_ctl(m_epfd, EPOLL_CTL_DEL, fd, nullptr);
    ::close(fd);
    m_conns[fd] = Conn{};
}

void HttpApi::pumpOut(Conn &c) {
    while (c.outOff < c.out.size()) {
        const ssize_t n = ::send(c.fd, c.out.data() + c.outOff,
                                 c.out.size() - c.outOff, MSG_NOSIGNAL);
        if (n > 0) { c.outOff += static_cast<std::size_t>(n); continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            epoll_event ev{};
            ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
            ev.data.fd = c.fd;
            epoll_ctl(m_epfd, EPOLL_CTL_MOD, c.fd, &ev);
            return;
        }
        closeConn(c.fd);
        return;
    }
    c.out.clear();
    c.outOff = 0;
    if (!c.sse) {
        // 普通短连接：发完即关
        closeConn(c.fd);
        return;
    }
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
    ev.data.fd = c.fd;
    epoll_ctl(m_epfd, EPOLL_CTL_MOD, c.fd, &ev);
}

void HttpApi::handleRequest(Conn &c) {
    const std::size_t hdrEnd = c.in.find("\r\n\r\n");
    if (hdrEnd == std::string::npos) return;
    std::istringstream first(c.in.substr(0, c.in.find("\r\n")));
    std::string method, target, ver;
    first >> method >> target >> ver;
    std::string path = target, query;
    const std::size_t q = target.find('?');
    if (q != std::string::npos) { path = target.substr(0, q); query = target.substr(q + 1); }
    const auto params = parseQuery(query);

    if (path == "/api/stream" && method == "GET") {
        const std::string hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n"
            "Cache-Control: no-cache\r\nConnection: keep-alive\r\n\r\n"
            "event: hello\ndata: {\"ok\":true}\n\n";
        c.out = hdr;
        c.sse = true;
        return;
    }
    if (path == "/api/status" && method == "GET") {
        c.out = httpResponse(200, "application/json; charset=utf-8", apiStatus());
    } else if (path == "/api/history" && method == "GET") {
        c.out = httpResponse(200, "application/json; charset=utf-8", apiHistory(params));
    } else if (path == "/api/alerts" && method == "GET") {
        c.out = httpResponse(200, "application/json; charset=utf-8", apiAlerts(params));
    } else if (path == "/api/config" && method == "POST") {
        const std::string body = c.in.substr(hdrEnd + 4);
        const auto cfg = parseQuery(body);
        if (cfg.count("high")) m_workers.setThresholds(
            static_cast<std::uint16_t>(std::min<std::uint64_t>(toU64(cfg.at("high"), 3500), 4095)),
            m_workers.low());
        if (cfg.count("low")) m_workers.setThresholds(
            m_workers.high(),
            static_cast<std::uint16_t>(std::min<std::uint64_t>(toU64(cfg.at("low"), 500), 4095)));
        c.out = httpResponse(200, "application/json; charset=utf-8", "{\"ok\":true}");
    } else if (path == "/" || path == "/index.html") {
        c.out = httpResponse(200, "text/html; charset=utf-8", dashboardHtml());
    } else {
        c.out = httpResponse(404, "application/json; charset=utf-8", "{\"error\":\"not found\"}");
    }
}

void HttpApi::pollSse(std::uint64_t now) {
    if (now - m_lastSse < 40) return;
    m_lastSse = now;
    Sample s;
    std::string chunk;
    int n = 0;
    while (n < 200 && m_workers.liveStream().pop(&s)) {
        chunk += "data: {\"d\":" + std::to_string(s.device_id) +
                 ",\"t\":" + std::to_string(s.ts) +
                 ",\"v\":" + std::to_string(s.val) +
                 ",\"s\":" + std::to_string(s.seq) +
                 ",\"a\":" + std::to_string(s.alert) + "}\n\n";
        ++n;
    }
    if (chunk.empty()) return;
    for (std::size_t fd = 0; fd < m_conns.size(); ++fd) {
        Conn &c = m_conns[fd];
        if (c.fd < 0 || !c.sse) continue;
        c.out += chunk;
        pumpOut(c);
    }
}

std::string HttpApi::apiStatus() const {
    std::ostringstream os;
    os << "{\"uptime_ms\":" << (nowMs() - m_gw.started_ms.load(std::memory_order_relaxed))
       << ",\"connections\":" << m_gw.connections_active.load(std::memory_order_relaxed)
       << ",\"frames\":" << m_gw.frames_received.load(std::memory_order_relaxed)
       << ",\"bad_frames\":" << m_gw.bad_frames.load(std::memory_order_relaxed)
       << ",\"queue_dropped\":" << m_gw.queue_dropped.load(std::memory_order_relaxed)
       << ",\"seq_lost\":" << m_gw.seq_lost.load(std::memory_order_relaxed)
       << ",\"seq_ooo\":" << m_gw.seq_ooo.load(std::memory_order_relaxed)
       << ",\"seq_dup\":" << m_gw.seq_dup.load(std::memory_order_relaxed)
       << ",\"processed\":" << m_workers.processed()
       << ",\"alerts\":" << m_workers.alerts()
       << ",\"pending\":{\"worker\":" << m_workers.pendingApprox()
       << ",\"db\":" << m_db.pendingApprox() << "}"
       << ",\"db\":{\"rows\":" << m_dbStats.rows_written.load(std::memory_order_relaxed)
       << ",\"batches\":" << m_dbStats.batches.load(std::memory_order_relaxed)
       << ",\"ms_total\":" << m_dbStats.db_ms_total.load(std::memory_order_relaxed)
       << ",\"max_batch_ms\":" << m_dbStats.db_max_batch_ms.load(std::memory_order_relaxed)
       << ",\"spill_records\":" << m_dbStats.spill_records.load(std::memory_order_relaxed)
       << ",\"spill_replays\":" << m_dbStats.spill_replays.load(std::memory_order_relaxed)
       << ",\"backpressure_drops\":" << m_dbStats.backpressure_drops.load(std::memory_order_relaxed)
       << "},\"thresholds\":{\"high\":" << m_workers.high()
       << ",\"low\":" << m_workers.low() << "},\"devices\":[";
    bool first = true;
    for (std::size_t i = 0; i < m_devices.size(); ++i) {
        DeviceSlot *s = m_devices.slot(i);
        const std::uint32_t id = s->device_id.load(std::memory_order_relaxed);
        if (!id) continue;
        if (!first) os << ',';
        first = false;
        os << "{\"id\":" << id
           << ",\"online\":" << (s->owner_fd.load(std::memory_order_acquire) >= 0 ? 1 : 0)
           << ",\"frames\":" << s->frames.load(std::memory_order_relaxed)
           << ",\"lost\":" << s->lost.load(std::memory_order_relaxed)
           << ",\"ooo\":" << s->ooo.load(std::memory_order_relaxed)
           << ",\"dup\":" << s->dup.load(std::memory_order_relaxed)
           << ",\"bad\":" << s->bad.load(std::memory_order_relaxed)
           << ",\"late\":" << s->queue->dropped()
           << ",\"ts\":" << s->last_ts.load(std::memory_order_relaxed)
           << ",\"val\":" << s->last_val.load(std::memory_order_relaxed)
           << ",\"alerts\":" << s->alerts.load(std::memory_order_relaxed)
           << "}";
    }
    os << "]}";
    return os.str();
}

std::string HttpApi::apiHistory(const std::unordered_map<std::string, std::string> &q) const {
    const std::uint32_t id = static_cast<std::uint32_t>(toU64(q.count("device_id") ? q.at("device_id") : "0"));
    const std::uint64_t to = q.count("to") ? toU64(q.at("to")) : 0x7FFFFFFFFFFFFFFFULL;
    const std::uint64_t from = q.count("from") ? toU64(q.at("from")) : 0;
    const int limit = static_cast<int>(std::min<std::uint64_t>(
        q.count("limit") ? toU64(q.at("limit"), 500) : 500, 10000));
    auto rows = m_db.queryHistory(id, from, to, limit);
    std::ostringstream os;
    os << "{\"device_id\":" << id << ",\"count\":" << rows.size() << ",\"rows\":[";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i) os << ',';
        os << "{\"t\":" << rows[i].ts << ",\"v\":" << rows[i].val << "}";
    }
    os << "]}";
    return os.str();
}

std::string HttpApi::apiAlerts(const std::unordered_map<std::string, std::string> &q) const {
    const std::uint32_t id = static_cast<std::uint32_t>(toU64(q.count("device_id") ? q.at("device_id") : "0"));
    const int limit = static_cast<int>(std::min<std::uint64_t>(
        q.count("limit") ? toU64(q.at("limit"), 100) : 100, 1000));
    auto rows = m_db.queryAlerts(id, limit);
    std::ostringstream os;
    os << "{\"count\":" << rows.size() << ",\"rows\":[";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i) os << ',';
        os << "{\"id\":" << rows[i].id << ",\"d\":" << rows[i].device_id
           << ",\"t\":" << rows[i].ts << ",\"v\":" << rows[i].val
           << ",\"rule\":\"" << jsonEscape(rows[i].rule) << "\"}";
    }
    os << "]}";
    return os.str();
}

std::string HttpApi::dashboardHtml() const {
    return R"HTML(<!doctype html><html lang="zh"><head><meta charset="utf-8">
<title>AO Gateway · 实时采集</title><style>
body{margin:0;background:#141821;color:#dfe5f0;font:14px/1.5 system-ui,sans-serif}
header{padding:14px 20px;background:#1c2230;border-bottom:1px solid #2c3446;display:flex;gap:24px;align-items:center}
h1{font-size:16px;margin:0;font-weight:500}span{color:#8fa0bd}
main{padding:16px 20px;display:grid;grid-template-columns:1fr 320px;gap:16px}
canvas{width:100%;height:420px;background:#10141c;border:1px solid #2c3446;border-radius:8px}
aside{background:#1c2230;border:1px solid #2c3446;border-radius:8px;padding:12px;max-height:460px;overflow:auto}
table{width:100%;border-collapse:collapse;font-size:12px}td,th{padding:5px 4px;border-bottom:1px solid #283042;text-align:right}
td:first-child,th:first-child{text-align:left}th{color:#8fa0bd;font-weight:500}
</style></head><body><header><h1>AO Gateway · epoll 采集网关</h1><span id="s"></span></header>
<main><canvas id="c" width="1200" height="420"></canvas><aside><table>
<thead><tr><th>设备</th><th>值</th><th>帧</th><th>丢</th><th>告警</th></tr></thead><tbody id="tb"></tbody></table>
<pre id="q" style="font-size:11px;color:#8fa0bd"></pre></aside></main><script>
const series=new Map(),ctx=document.getElementById('c').getContext('2d');
const es=new EventSource('/api/stream');
es.onmessage=e=>{const d=JSON.parse(e.data);let a=series.get(d.d);if(!a){a=[];series.set(d.d,a)}a.push([d.t,d.v]);if(a.length>600)a.shift()};
setInterval(()=>{fetch('/api/status').then(r=>r.json()).then(s=>{
document.getElementById('s').textContent=`连接 ${s.connections} · 帧 ${s.frames} · 处理 ${s.processed} · 入库 ${s.db.rows} · 背压 ${s.db.spill_records}`;
document.getElementById('q').textContent=`worker队列 ${s.pending.worker} / db队列 ${s.pending.db}\n单批最大 ${s.db.max_batch_ms} ms · 坏帧 ${s.bad_frames} · 序号丢 ${s.seq_lost}`;
document.getElementById('tb').innerHTML=s.devices.map(d=>`<tr><td>${d.id}${d.online?'':' (off)'}</td><td>${d.val}</td><td>${d.frames}</td><td>${d.lost+d.late}</td><td>${d.alerts}</td></tr>`).join('');
})},1000);
setInterval(()=>{ctx.clearRect(0,0,1200,420);let i=0;for(const [id,a] of series){
ctx.strokeStyle=`hsl(${(id*67)%360} 70% 62%)`;ctx.lineWidth=1.5;ctx.beginPath();
const tmax=Date.now();for(let k=0;k<a.length;k++){const x=1200-(tmax-a[k][0])/12000*1200,y=420-a[k][1]/4095*400-10;
if(k===0)ctx.moveTo(x,y);else ctx.lineTo(x,y)}ctx.stroke();if(i++>20)break;}},60);
</script></body></html>)HTML";
}
