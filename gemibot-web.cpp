// Compile: g++ -O2 -std=c++17 gemibot-web.cpp -o gemibot-web -lpthread
#include "httplib.h"
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json;

bool sendAll(int sock, const std::string& data) {
    size_t total = 0;
    while (total < data.size()) {
        ssize_t sent = send(sock, data.data() + total, data.size() - total, 0);
        if (sent <= 0) return false;
        total += static_cast<size_t>(sent);
    }
    return true;
}

bool recvLine(int sock, std::string& out_line) {
    out_line.clear();
    char ch;
    while (true) {
        ssize_t n = recv(sock, &ch, 1, 0);
        if (n <= 0) return false;
        if (ch == '\n') return true;
        if (ch != '\r') out_line.push_back(ch);
    }
}

int connectToServer(const std::string& host, int port, std::string& out_error) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    std::string port_str = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
        out_error = "Could not resolve server host: " + host;
        return -1;
    }
    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(res);
        out_error = "Failed to create client socket";
        return -1;
    }
    if (connect(sock, res->ai_addr, res->ai_addrlen) < 0) {
        close(sock);
        freeaddrinfo(res);
        out_error = "Could not connect to server at " + host + ":" + port_str;
        return -1;
    }
    freeaddrinfo(res);
    return sock;
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string base64Decode(const std::string& in) {
    static const std::string chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<int> T(256, -1);
    for (int i = 0; i < 64; i++) T[static_cast<unsigned char>(chars[i])] = i;

    std::string out;
    int val = 0, valb = -8;
    for (unsigned char c : in) {
        if (T[c] == -1) break;
        val = (val << 6) + T[c];
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

bool checkBasicAuth(const httplib::Request& req, const std::string& expected_pass, std::string& out_user) {
    auto it = req.headers.find("Authorization");
    if (it != req.headers.end() && it->second.rfind("Basic ", 0) == 0) {
        std::string decoded = base64Decode(it->second.substr(6));
        size_t colon = decoded.find(':');
        if (colon != std::string::npos) {
            out_user = trim(decoded.substr(0, colon));
            if (expected_pass.empty() || decoded.substr(colon + 1) == expected_pass) {
                return true;
            }
            return false;
        }
    }
    return expected_pass.empty();
}

fs::path getExecutableDir() {
    char buf[4096];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        return fs::path(buf).parent_path();
    }
    return fs::current_path();
}

struct WebConfig {
    int web_port = 8088;
    std::string web_password = "";
    std::string srv_host = "127.0.0.1";
    int srv_port = 8765;
    std::string user_id = "web";
    std::string backend = "gemini";
    bool hide_exec = false;
};

WebConfig loadWebConfig(const fs::path& path) {
    WebConfig cfg;
    std::ifstream f(path);
    if (!f.is_open()) return cfg;

    std::string line;
    while (std::getline(f, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';' || t[0] == '[') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = toLower(trim(t.substr(0, eq)));
        std::string val = trim(t.substr(eq + 1));
        if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') || (val.front() == '\'' && val.back() == '\''))) {
            val = val.substr(1, val.size() - 2);
        }

        if (key == "host") cfg.srv_host = val;
        else if (key == "port") { try { cfg.srv_port = std::stoi(val); } catch (...) {} }
        else if (key == "web_port") { try { cfg.web_port = std::stoi(val); } catch (...) {} }
        else if (key == "web_password") cfg.web_password = val;
        else if (key == "user_id" || key == "user") cfg.user_id = val;
        else if (key == "backend") cfg.backend = toLower(val);
        else if (key == "hide_exec") {
            std::string lv = toLower(val);
            cfg.hide_exec = (lv == "1" || lv == "true" || lv == "yes" || lv == "on");
        }
    }
    return cfg;
}

// --- Per-User Upstream Session ---
struct UserSession {
    std::string user_id;
    std::string srv_host;
    int srv_port;

    std::mutex sock_mtx;
    int sock = -1;
    std::atomic<bool> connected{false};
    std::atomic<bool> active{true};
    std::atomic<int> sse_clients{0};
    std::atomic<int64_t> last_seen_sec{0};

    std::string backend_mode = "gemini";
    bool private_mode = false;
    bool mute_streams = false;
    bool hide_exec = false;

    std::mutex event_mtx;
    std::condition_variable event_cv;
    uint64_t next_id = 1;
    std::deque<std::pair<uint64_t, std::string>> history;

    UserSession(std::string uid, const WebConfig& cfg)
        : user_id(std::move(uid)),
          srv_host(cfg.srv_host),
          srv_port(cfg.srv_port),
          backend_mode(cfg.backend),
          hide_exec(cfg.hide_exec) {
        touch();
    }

    void touch() {
        auto now = std::chrono::steady_clock::now().time_since_epoch();
        last_seen_sec = std::chrono::duration_cast<std::chrono::seconds>(now).count();
    }

    void pushEvent(const Json& ev) {
        std::lock_guard<std::mutex> lock(event_mtx);
        history.emplace_back(next_id++, ev.dump(-1, ' ', false, Json::error_handler_t::replace));
        if (history.size() > 100) history.pop_front();
        event_cv.notify_all();
    }

    bool sendJson(const Json& msg) {
        std::lock_guard<std::mutex> lock(sock_mtx);
        if (sock < 0 || !connected) return false;
        return sendAll(sock, msg.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n");
    }

    void stop() {
        active = false;
        std::lock_guard<std::mutex> lock(sock_mtx);
        if (sock >= 0) {
            shutdown(sock, SHUT_RDWR);
            close(sock);
            sock = -1;
        }
        connected = false;
        event_cv.notify_all();
    }
};

void runUserBackendLoop(std::shared_ptr<UserSession> sess) {
    while (sess->active) {
        std::string err;
        int sock = connectToServer(sess->srv_host, sess->srv_port, err);
        if (sock < 0) {
            sess->connected = false;
            std::this_thread::sleep_for(std::chrono::seconds(3));
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(sess->sock_mtx);
            if (!sess->active) {
                close(sock);
                return;
            }
            sess->sock = sock;
            sess->connected = true;
        }
        sess->sendJson(Json{{"command", "register"}, {"user_id", sess->user_id}});
        sess->pushEvent(Json{{"type", "system"}, {"text", "[Connected to gemibot --server at " + sess->srv_host + ":" + std::to_string(sess->srv_port) + " as " + sess->user_id + "]"}});

        std::string line;
        while (sess->active && recvLine(sock, line)) {
            Json msg = Json::parse(line, nullptr, false);
            if (msg.is_discarded()) continue;
            std::string mtype = msg.value("type", "");
            if (mtype == "stream" && sess->mute_streams) continue;
            if (mtype == "broadcast" && toLower(msg.value("from", "")) == toLower(sess->user_id)) continue;
            sess->pushEvent(msg);
        }

        {
            std::lock_guard<std::mutex> lock(sess->sock_mtx);
            if (sess->sock >= 0) {
                close(sess->sock);
                sess->sock = -1;
            }
            sess->connected = false;
        }
        if (!sess->active) break;
        sess->pushEvent(Json{{"type", "error"}, {"text", "[Disconnected from gemibot --server. Reconnecting...]"}});
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}

struct SessionManager {
    WebConfig cfg;
    std::mutex mtx;
    std::map<std::string, std::shared_ptr<UserSession>> sessions;

    explicit SessionManager(const WebConfig& c) : cfg(c) {}

    std::shared_ptr<UserSession> getOrCreate(const std::string& raw_user) {
        std::string uid = raw_user.empty() ? cfg.user_id : raw_user;
        std::string key = toLower(uid);

        std::lock_guard<std::mutex> lock(mtx);
        auto it = sessions.find(key);
        if (it != sessions.end() && it->second->active) {
            it->second->touch();
            return it->second;
        }

        auto sess = std::make_shared<UserSession>(uid, cfg);
        sessions[key] = sess;
        std::thread(runUserBackendLoop, sess).detach();
        std::cout << "[gemibot-web] Started session for user '" << uid << "'\n";
        return sess;
    }

    void cleanupIdle(int max_idle_sec = 600) {
        using Seconds = std::chrono::seconds;
        using MutexLock = std::lock_guard<std::mutex>;
        using SessionPtr = std::shared_ptr<UserSession>;
        using SessionVec = std::vector<SessionPtr>;

        auto now = std::chrono::duration_cast<Seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

        SessionVec expired;
        {
            MutexLock lock(mtx);
            for (auto it = sessions.begin(); it != sessions.end(); ) {
                auto& s = it->second;
                if (s->sse_clients <= 0 && (now - s->last_seen_sec.load()) > max_idle_sec) {
                    expired.push_back(s);
                    it = sessions.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& s : expired) {
            std::cout << "[gemibot-web] Closing idle session for user '" << s->user_id << "'\n";
            s->stop();
        }
    }
};

std::string loadFile(const std::string& path) {
    std::ifstream f(path);
    if (!f.is_open()) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void reaperWorker(SessionManager* mgr) {
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        mgr->cleanupIdle(600);
    }
}

int main(int argc, char* argv[]) {
    signal(SIGPIPE, SIG_IGN);

    using MutexLock = std::lock_guard<std::mutex>;
    using UniqueLock = std::unique_lock<std::mutex>;
    using StringVec = std::vector<std::string>;

    fs::path config_path = getExecutableDir() / "config.ini";
    if (!fs::exists(config_path)) {
        config_path = fs::exists("/etc/gemibot/config.ini") ? "/etc/gemibot/config.ini" : "config.ini";
    }

    WebConfig cfg = loadWebConfig(config_path);
    std::string html_path = (getExecutableDir() / "index.html").string();
    if (!fs::exists(html_path)) html_path = "index.html";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "-c" || arg == "--config") && i + 1 < argc) {
            cfg = loadWebConfig(argv[++i]);
        } else if ((arg == "-p" || arg == "--web-port") && i + 1 < argc) {
            cfg.web_port = std::stoi(argv[++i]);
        } else if ((arg == "--password") && i + 1 < argc) {
            cfg.web_password = argv[++i];
        } else if ((arg == "-h" || arg == "--host") && i + 1 < argc) {
            cfg.srv_host = argv[++i];
        } else if ((arg == "-s" || arg == "--server-port") && i + 1 < argc) {
            cfg.srv_port = std::stoi(argv[++i]);
        } else if ((arg == "-u" || arg == "--user") && i + 1 < argc) {
            cfg.user_id = argv[++i];
        } else if (arg == "--ui" && i + 1 < argc) {
            html_path = argv[++i];
        } else if (arg == "--offline" || arg == "--local") {
            cfg.backend = "local";
        } else if (arg == "--online" || arg == "--gemini") {
            cfg.backend = "gemini";
        } else if (arg == "--hide-exec") {
            cfg.hide_exec = true;
        }
    }

    SessionManager mgr(cfg);
    std::thread(reaperWorker, &mgr).detach();

    httplib::Server svr;

    svr.set_pre_routing_handler([&](const httplib::Request& req, httplib::Response& res) {
        std::string auth_user;
        if (!checkBasicAuth(req, cfg.web_password, auth_user)) {
            std::string realm = "Basic realm=" + std::string(1, '"') + "Gemibot Web" + std::string(1, '"');
            res.set_header("WWW-Authenticate", realm);
            res.status = 401;
            res.set_content("Unauthorized", "text/plain");
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });

    auto resolveSession = [&](const httplib::Request& req) {
        std::string auth_user;
        checkBasicAuth(req, cfg.web_password, auth_user);
        return mgr.getOrCreate(auth_user);
    };

    svr.Get("/", [&](const httplib::Request& req, httplib::Response& res) {
        resolveSession(req);
        std::string html = loadFile(html_path);
        if (html.empty()) {
            res.status = 404;
            res.set_content("Missing UI file: " + html_path, "text/plain");
            return;
        }
        res.set_content(html, "text/html");
    });

    svr.Get("/api/state", [&](const httplib::Request& req, httplib::Response& res) {
        auto sess = resolveSession(req);
        Json j = {
            {"connected", sess->connected.load()},
            {"user_id", sess->user_id},
            {"backend", sess->backend_mode},
            {"private", sess->private_mode},
            {"mute", sess->mute_streams},
            {"hide_exec", sess->hide_exec},
            {"target", cfg.srv_host + ":" + std::to_string(cfg.srv_port)}
        };
        res.set_content(j.dump(), "application/json");
    });

    svr.Get("/events", [&](const httplib::Request& req, httplib::Response& res) {
        auto sess = resolveSession(req);
        res.set_chunked_content_provider("text/event-stream", [sess](size_t, httplib::DataSink& sink) {
            sess->sse_clients++;
            uint64_t last_seen = 0;
            {
                MutexLock lock(sess->event_mtx);
                if (!sess->history.empty()) last_seen = sess->history.front().first - 1;
            }
            while (sink.is_writable() && sess->active) {
                sess->touch();
                StringVec batch;
                {
                    UniqueLock lock(sess->event_mtx);
                    sess->event_cv.wait_for(lock, std::chrono::seconds(15), [sess, last_seen]() {
                        return !sess->active || (!sess->history.empty() && sess->history.back().first > last_seen);
                    });
                    for (const auto& item : sess->history) {
                        if (item.first > last_seen) {
                            batch.push_back(item.second);
                            last_seen = item.first;
                        }
                    }
                }
                if (batch.empty()) {
                    if (!sink.write(": keepalive\n\n", 13)) break;
                } else {
                    for (const auto& payload : batch) {
                        std::string frame = "data: " + payload + "\n\n";
                        if (!sink.write(frame.data(), frame.size())) {
                            sess->sse_clients--;
                            return false;
                        }
                    }
                }
            }
            sess->sse_clients--;
            return false;
        });
    });

    svr.Post("/api/send", [&](const httplib::Request& req, httplib::Response& res) {
        auto sess = resolveSession(req);
        Json body = Json::parse(req.body, nullptr, false);
        std::string line = body.is_discarded() ? trim(req.body) : trim(body.value("text", ""));
        std::string lower = toLower(line);

        if (line.empty()) {
            res.set_content(Json{{"ok", true}}.dump(), "application/json");
            return;
        }

        if (lower == "/offline" || lower == "/local") {
            sess->backend_mode = "local";
            sess->pushEvent(Json{{"type", "system"}, {"text", "[Switched to OFFLINE llama-server on server]"}});
        } else if (lower == "/online" || lower == "/gemini") {
            sess->backend_mode = "gemini";
            sess->pushEvent(Json{{"type", "system"}, {"text", "[Switched to ONLINE Gemini on server]"}});
        } else if (lower == "/silent") {
            sess->mute_streams = !sess->mute_streams;
            sess->pushEvent(Json{{"type", "system"}, {"text", sess->mute_streams ? "[Stream alerts MUTED]" : "[Stream alerts UNMUTED]"}});
        } else if (lower == "/execview" || lower == "/toggleexec") {
            sess->hide_exec = !sess->hide_exec;
            sess->pushEvent(Json{{"type", "system"}, {"text", sess->hide_exec ? "[Exec output HIDDEN — showing final answers only]" : "[Exec output VISIBLE]"}});
        } else if (lower == "/private") {
            sess->private_mode = true;
            sess->pushEvent(Json{{"type", "system"}, {"text", "[Switched to PRIVATE thread for '" + sess->user_id + "']"}});
        } else if (lower == "/global") {
            sess->private_mode = false;
            sess->pushEvent(Json{{"type", "system"}, {"text", "[Switched to GLOBAL shared thread]"}});
        } else if (lower == "/ping") {
            sess->sendJson(Json{{"command", "ping"}, {"user_id", sess->user_id}, {"backend", sess->backend_mode}});
        } else if (lower == "/users" || lower == "/who") {
            sess->sendJson(Json{{"command", "users"}, {"user_id", sess->user_id}});
        } else if (lower == "/memory") {
            sess->sendJson(Json{{"command", "memory"}, {"user_id", sess->user_id}});
        } else if (lower.rfind("/remember", 0) == 0) {
            sess->sendJson(Json{{"command", "remember"}, {"user_id", sess->user_id}, {"text", trim(line.substr(9))}});
        } else if (lower == "/keywords" || lower.rfind("/keywords ", 0) == 0) {
            std::string arg = (line.size() > 9) ? trim(line.substr(9)) : "";
            sess->sendJson(Json{{"command", "keywords"}, {"user_id", sess->user_id}, {"text", arg}});
        } else if (lower == "/stop" || lower.rfind("/stop ", 0) == 0) {
            std::string arg = (line.size() > 5) ? trim(line.substr(5)) : "";
            sess->sendJson(Json{{"command", "stop"}, {"user_id", sess->user_id}, {"text", arg}});
        } else if (lower.rfind("/exec", 0) == 0) {
            sess->sendJson(Json{{"command", "exec"}, {"user_id", sess->user_id}, {"text", trim(line.substr(5))}});
        } else if (lower == "/clear" || lower == "/reset") {
            sess->sendJson(Json{{"command", "clear"}, {"user_id", sess->user_id}, {"private", sess->private_mode}});
        } else {
if (!sess->sendJson(Json{{"prompt", line}, {"user_id", sess->user_id}, {"private", sess->private_mode}, {"backend", sess->backend_mode}})) {
sess->pushEvent(Json{{"type", "error"}, {"text", "Not connected to gemibot --server"}});
}
}
res.set_content(Json{{"ok", true}}.dump(), "application/json");
});
std::cout << "gemibot-web listening on 0.0.0.0:" << cfg.web_port
<< " -> multi-user bridge to " << cfg.srv_host << ":" << cfg.srv_port
<< (cfg.web_password.empty() ? " [no auth]\n" : " [password protected]\n");
svr.listen("0.0.0.0", cfg.web_port);
return 0;
}
