#include "ss/url.h"

#include <string>
#include <vector>

namespace ss {

namespace {

bool ParsePort(const std::string& s, int& out) {
    if (s.empty() || s.size() > 5) return false;
    int v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    if (v <= 0 || v > 65535) return false;
    out = v;
    return true;
}

std::vector<std::string> SplitPath(const std::string& p) {
    std::vector<std::string> segs;
    std::string cur;
    for (char c : p) {
        if (c == '/') {
            if (!cur.empty()) segs.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) segs.push_back(cur);
    return segs;
}

std::string RstripSlash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

}  // namespace

RtmpTarget ParseRtmpTarget(const std::string& url, const std::string& key) {
    RtmpTarget r;
    const std::string u = Trim(url);
    const std::string k = Trim(key);

    if (u.empty()) {
        r.error = "推流地址为空";
        return r;
    }

    const size_t schemePos = u.find("://");
    if (schemePos == std::string::npos) {
        r.error = "推流地址缺少协议前缀，应形如 rtmp://主机/应用";
        return r;
    }
    r.scheme = ToLowerAscii(u.substr(0, schemePos));
    if (r.scheme != "rtmp" && r.scheme != "rtmps") {
        r.error = "仅支持 rtmp:// 或 rtmps://";
        return r;
    }

    const std::string rest = u.substr(schemePos + 3);
    std::string hostport, path;
    const size_t slash = rest.find('/');
    if (slash == std::string::npos) {
        hostport = rest;
    } else {
        hostport = rest.substr(0, slash);
        path = rest.substr(slash + 1);
    }

    if (hostport.empty()) {
        r.error = "推流地址缺少主机名";
        return r;
    }
    if (hostport.find('[') != std::string::npos) {
        r.error = "暂不支持 IPv6 地址";
        return r;
    }
    if (hostport.find(' ') != std::string::npos) {
        r.error = "主机名中包含空格";
        return r;
    }

    r.port = (r.scheme == "rtmps") ? 443 : 1935;
    const size_t colon = hostport.rfind(':');
    if (colon != std::string::npos) {
        r.host = hostport.substr(0, colon);
        const std::string ps = hostport.substr(colon + 1);
        if (!ParsePort(ps, r.port)) {
            r.error = "端口号非法";
            return r;
        }
        r.portExplicit = true;
    } else {
        r.host = hostport;
    }
    if (r.host.empty()) {
        r.error = "推流地址缺少主机名";
        return r;
    }
    r.hostLower = ToLowerAscii(r.host);

    // ---- app / stream：key 视为不透明的流名，app 取 url 的整段路径 ----
    const std::vector<std::string> segs = SplitPath(path);
    if (segs.empty()) {
        r.error = "推流地址缺少应用/流名称";
        return r;
    }
    std::string appAll = segs[0];
    for (size_t i = 1; i < segs.size(); ++i) appAll += "/" + segs[i];

    if (!k.empty()) {
        // FMLE 形态：rtmp://host/app[/sub] + key
        r.app = appAll;
        r.streamName = k;
    } else if (segs.size() == 1) {
        r.app.clear();
        r.streamName = segs[0];
    } else {
        r.app = segs[0];
        for (size_t i = 1; i + 1 < segs.size(); ++i) r.app += "/" + segs[i];
        r.streamName = segs.back();
    }

    // ---- 拼接（唯一实现）----
    std::string target = u;
    if (k.empty()) {
        target = RstripSlash(target);
    } else {
        if (target.empty() || target.back() != '/') target += '/';
        target += k;
    }
    r.target = target;
    r.ok = true;
    return r;
}

}  // namespace ss
