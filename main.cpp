#define _CRT_SECURE_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")

struct UserRecord {
    std::string email;
    std::string password;
    std::string role; // "admin" or "user"
};

struct ReviewItem {
    std::string author;
    int stars;
    std::string comment;
};

struct SchoolData {
    int id;
    std::string name;
    float rating;
    std::string meta;
    std::string openDate;
    std::string description;
    std::string imageUrl;
    std::string submittedBy;
    std::vector<ReviewItem> reviews;
};

struct SessionInfo {
    std::string email;
    std::string role;
};

static const char* USERS_DB_FILE = "users_db.txt";
static const char* APPROVED_DB_FILE = "schools_db.txt";
static const char* PENDING_DB_FILE = "pending_schools_db.txt";
static const char* REVIEWS_DB_FILE = "reviews_db.txt";

static std::mutex g_stateMutex;
static std::unordered_map<std::string, SessionInfo> g_sessions;
static int g_nextSchoolId = 100;

static std::vector<UserRecord> g_users;
static std::vector<SchoolData> g_schools;
static std::vector<SchoolData> g_pendingSchools;

static std::string StripUtf8Bom(const std::string& s) {
    if (s.size() >= 3 &&
        (unsigned char)s[0] == 0xEF &&
        (unsigned char)s[1] == 0xBB &&
        (unsigned char)s[2] == 0xBF) {
        return s.substr(3);
    }
    return s;
}

static std::string Trim(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

static std::string ToLower(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

static std::string EscapeFieldForDb(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '|') out += "&#124;";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') {}
        else out.push_back(c);
    }
    return Trim(out);
}

static std::string UnescapeFieldFromDb(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char nxt = s[++i];
            if (nxt == 'n') out.push_back('\n');
            else if (nxt == 'r') out.push_back('\r');
            else if (nxt == 't') out.push_back('\t');
            else out.push_back(nxt);
        }
        else if (s.compare(i, 6, "&#124;") == 0) {
            out.push_back('|');
            i += 5;
        }
        else {
            out.push_back(s[i]);
        }
    }
    return out;
}

static std::vector<std::string> SplitPipe(const std::string& line) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = line.find('|', start);
        if (pos == std::string::npos) {
            parts.push_back(Trim(line.substr(start)));
            break;
        }
        parts.push_back(Trim(line.substr(start, pos - start)));
        start = pos + 1;
    }
    return parts;
}

static std::string GenerateSessionId() {
    static std::mutex rngMutex;
    static std::mt19937_64 rng([]() {
        std::random_device rd;
        return rd();
        }());
    std::lock_guard<std::mutex> lk(rngMutex);
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
        (unsigned long long)rng(), (unsigned long long)rng());
    return std::string(buf);
}

static std::string ExtractCookieSid(const std::string& headers) {
    std::string low = ToLower(headers);
    size_t cpos = low.find("cookie:");
    if (cpos == std::string::npos) return "";
    size_t eol = headers.find("\r\n", cpos);
    std::string cookieLine = headers.substr(cpos + 7, eol == std::string::npos ? std::string::npos : eol - (cpos + 7));
    size_t start = 0;
    while (start < cookieLine.size()) {
        size_t semi = cookieLine.find(';', start);
        std::string token = Trim(cookieLine.substr(start, semi == std::string::npos ? std::string::npos : semi - start));
        size_t eq = token.find('=');
        if (eq != std::string::npos) {
            std::string k = ToLower(Trim(token.substr(0, eq)));
            if (k == "oc_sid") {
                return Trim(token.substr(eq + 1));
            }
        }
        if (semi == std::string::npos) break;
        start = semi + 1;
    }
    return "";
}

static void GetActiveIdentity(const std::string& sid, std::string& outUser, std::string& outRole) {
    outUser.clear();
    outRole.clear();
    if (!sid.empty()) {
        auto it = g_sessions.find(sid);
        if (it != g_sessions.end()) {
            outUser = it->second.email;
            outRole = it->second.role;
        }
    }
}

static void SetActiveIdentity(const std::string& sid, const std::string& email, const std::string& role) {
    if (sid.empty()) return;
    if (email.empty()) g_sessions.erase(sid);
    else g_sessions[sid] = { email, role };
}

static void RecalculateRating(SchoolData& s) {
    if (s.reviews.empty()) return;
    float sum = 0.0f;
    for (const auto& r : s.reviews) sum += (float)r.stars;
    s.rating = sum / (float)s.reviews.size();
}

static void SaveUsersDb() {
    std::ofstream ofs(USERS_DB_FILE, std::ios::trunc);
    if (!ofs) return;
    for (const auto& u : g_users) {
        ofs << EscapeFieldForDb(u.email) << "|"
            << EscapeFieldForDb(u.password) << "|"
            << EscapeFieldForDb(u.role) << "\n";
    }
}

static void LoadUsersDb() {
    g_users.clear();
    std::ifstream ifs(USERS_DB_FILE);
    std::string line;
    bool firstLine = true;
    while (std::getline(ifs, line)) {
        if (firstLine) {
            line = StripUtf8Bom(line);
            firstLine = false;
        }
        line = Trim(line);
        if (line.empty()) continue;
        auto parts = SplitPipe(line);
        if (parts.size() >= 3 && !parts[0].empty()) {
            std::string email = UnescapeFieldFromDb(parts[0]);
            std::string pass = UnescapeFieldFromDb(parts[1]);
            std::string role = ToLower(UnescapeFieldFromDb(parts[2]));
            if (role != "admin") role = "user";
            g_users.push_back({ email, pass, role });
        }
    }

    if (g_users.empty()) {
        g_users.push_back({ "admin@campus.edu", "admin123", "admin" });
        g_users.push_back({ "user@campus.edu", "user123", "user" });
        SaveUsersDb();
    }
}

static void SaveReviewsDb() {
    std::ofstream ofs(REVIEWS_DB_FILE, std::ios::trunc);
    if (!ofs) return;
    for (const auto& s : g_schools) {
        for (const auto& r : s.reviews) {
            ofs << s.id << "|"
                << EscapeFieldForDb(r.author) << "|"
                << r.stars << "|"
                << EscapeFieldForDb(r.comment) << "\n";
        }
    }
}

static void SaveSchoolsFile(const char* filename, const std::vector<SchoolData>& list) {
    std::ofstream ofs(filename, std::ios::trunc);
    if (!ofs) return;
    for (const auto& s : list) {
        ofs << s.id << "|"
            << EscapeFieldForDb(s.name) << "|"
            << s.rating << "|"
            << EscapeFieldForDb(s.meta) << "|"
            << EscapeFieldForDb(s.openDate) << "|"
            << EscapeFieldForDb(s.description) << "|"
            << EscapeFieldForDb(s.imageUrl) << "|"
            << EscapeFieldForDb(s.submittedBy) << "\n";
    }
}

static void LoadSchoolsFile(const char* filename, std::vector<SchoolData>& outList, bool defaultSeed) {
    outList.clear();
    std::ifstream ifs(filename);
    std::string line;
    bool firstLine = true;
    while (std::getline(ifs, line)) {
        if (firstLine) {
            line = StripUtf8Bom(line);
            firstLine = false;
        }
        line = Trim(line);
        if (line.empty()) continue;
        auto parts = SplitPipe(line);
        if (parts.size() >= 4) {
            SchoolData s;
            s.id = std::atoi(parts[0].c_str());
            s.name = UnescapeFieldFromDb(parts[1]);
            s.rating = (float)std::atof(parts[2].c_str());
            if (s.rating <= 0.0f) s.rating = 5.0f;
            s.meta = UnescapeFieldFromDb(parts[3]);
            s.openDate = (parts.size() >= 5) ? UnescapeFieldFromDb(parts[4]) : "TBA";
            s.description = (parts.size() >= 6) ? UnescapeFieldFromDb(parts[5]) : "Campus tour and program overview.";
            s.imageUrl = (parts.size() >= 7) ? UnescapeFieldFromDb(parts[6]) : "";
            s.submittedBy = (parts.size() >= 8) ? UnescapeFieldFromDb(parts[7]) : "system";
            if (s.id >= g_nextSchoolId) g_nextSchoolId = s.id + 1;
            if (!s.name.empty()) outList.push_back(s);
        }
    }

    if (outList.empty() && defaultSeed) {
        outList = {
            {
                1, "Example International School", 4.8f, "Yangon - International",
                "2026-12-15 (9:00 AM - 3:00 PM)",
                "Meet faculty, tour STEM labs, and explore international scholarship programs.",
                "", "system",
                {
                    { "Aung Min", 5, "Strong international curriculum and supportive teachers." },
                    { "Su Myat", 5, "Clean campus and good extracurricular clubs." }
                }
            },
            {
                2, "Example Academy", 4.5f, "Mandalay - Private School",
                "2026-12-20 (10:00 AM - 2:00 PM)",
                "Guided campus walk, academic counseling, and student club showcase.",
                "", "system",
                {
                    { "Kyaw Zin", 4, "Focused academic environment with helpful staff." },
                    { "Hnin Wai", 5, "Great science labs and student community." }
                }
            },
            {
                3, "Example School", 4.2f, "Nay Pyi Taw - High School",
                "2027-01-05 (9:30 AM - 1:30 PM)",
                "Open classroom sessions and admissions Q&A for prospective students.",
                "", "system",
                {
                    { "Thura", 4, "Solid high school prep and friendly classmates." }
                }
            }
        };
        SaveSchoolsFile(filename, outList);
        SaveReviewsDb();
    }
}

static void LoadReviewsDb() {
    std::ifstream ifs(REVIEWS_DB_FILE);
    if (!ifs) {
        SaveReviewsDb();
        return;
    }
    for (auto& s : g_schools) s.reviews.clear();

    std::string line;
    bool firstLine = true;
    while (std::getline(ifs, line)) {
        if (firstLine) {
            line = StripUtf8Bom(line);
            firstLine = false;
        }
        line = Trim(line);
        if (line.empty()) continue;
        auto parts = SplitPipe(line);
        if (parts.size() >= 4) {
            int sid = std::atoi(parts[0].c_str());
            int stars = (std::max)(1, (std::min)(5, std::atoi(parts[2].c_str())));
            for (auto& s : g_schools) {
                if (s.id == sid) {
                    s.reviews.push_back({
                        UnescapeFieldFromDb(parts[1]),
                        stars,
                        UnescapeFieldFromDb(parts[3])
                        });
                    break;
                }
            }
        }
    }
    for (auto& s : g_schools) RecalculateRating(s);
}

static std::string UrlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out.push_back(' ');
        }
        else if (s[i] == '%' && i + 2 < s.size()) {
            char hex[3] = { s[i + 1], s[i + 2], 0 };
            char* endp = nullptr;
            long val = std::strtol(hex, &endp, 16);
            if (endp == hex + 2) {
                out.push_back((char)val);
                i += 2;
            }
            else {
                out.push_back(s[i]);
            }
        }
        else {
            out.push_back(s[i]);
        }
    }
    return out;
}

static std::string ExtractJsonString(const std::string& body, const std::string& key) {
    std::string pat = "\"" + key + "\"";
    size_t kpos = body.find(pat);
    if (kpos == std::string::npos) return "";
    size_t cpos = body.find(':', kpos + pat.size());
    if (cpos == std::string::npos) return "";
    size_t q1 = body.find('"', cpos + 1);
    if (q1 == std::string::npos) return "";
    std::string out;
    for (size_t i = q1 + 1; i < body.size(); ++i) {
        char c = body[i];
        if (c == '\\' && i + 1 < body.size()) {
            char nxt = body[++i];
            if (nxt == 'n') out.push_back('\n');
            else if (nxt == 'r') out.push_back('\r');
            else if (nxt == 't') out.push_back('\t');
            else out.push_back(nxt);
        }
        else if (c == '"') {
            break;
        }
        else {
            out.push_back(c);
        }
    }
    return out;
}

static int ExtractJsonInt(const std::string& body, const std::string& key, int fallback) {
    std::string pat = "\"" + key + "\"";
    size_t kpos = body.find(pat);
    if (kpos == std::string::npos) return fallback;
    size_t cpos = body.find(':', kpos + pat.size());
    if (cpos == std::string::npos) return fallback;
    size_t i = cpos + 1;
    while (i < body.size() && (body[i] == ' ' || body[i] == '\t')) ++i;
    int sign = 1;
    if (i < body.size() && body[i] == '-') { sign = -1; ++i; }
    bool any = false;
    int val = 0;
    while (i < body.size() && std::isdigit((unsigned char)body[i])) {
        any = true;
        val = val * 10 + (body[i] - '0');
        ++i;
    }
    return any ? sign * val : fallback;
}

static std::string EscapeJson(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    return out;
}

static std::string BuildSchoolsJson(const std::string& query, const std::string& curUser, const std::string& curRole) {
    std::string lq = ToLower(query);
    std::ostringstream oss;
    oss << "{\"currentUser\":\"" << EscapeJson(curUser)
        << "\",\"currentRole\":\"" << EscapeJson(curRole)
        << "\",\"pendingCount\":" << g_pendingSchools.size()
        << ",\"schools\":[";
    bool firstSchool = true;
    for (const auto& s : g_schools) {
        bool match = lq.empty() ||
            ToLower(s.name).find(lq) != std::string::npos ||
            ToLower(s.meta).find(lq) != std::string::npos ||
            ToLower(s.description).find(lq) != std::string::npos;
        if (!match) continue;

        if (!firstSchool) oss << ",";
        firstSchool = false;

        char ratingBuf[24];
        std::snprintf(ratingBuf, sizeof(ratingBuf), "%.1f", s.rating);

        oss << "{"
            << "\"id\":" << s.id << ","
            << "\"name\":\"" << EscapeJson(s.name) << "\","
            << "\"rating\":" << ratingBuf << ","
            << "\"meta\":\"" << EscapeJson(s.meta) << "\","
            << "\"openDate\":\"" << EscapeJson(s.openDate) << "\","
            << "\"description\":\"" << EscapeJson(s.description) << "\","
            << "\"imageUrl\":\"" << EscapeJson(s.imageUrl) << "\","
            << "\"submittedBy\":\"" << EscapeJson(s.submittedBy) << "\","
            << "\"reviews\":[";

        for (size_t i = 0; i < s.reviews.size(); ++i) {
            if (i > 0) oss << ",";
            const auto& r = s.reviews[i];
            oss << "{"
                << "\"author\":\"" << EscapeJson(r.author) << "\","
                << "\"stars\":" << r.stars << ","
                << "\"comment\":\"" << EscapeJson(r.comment) << "\""
                << "}";
        }
        oss << "]}";
    }
    oss << "]}";
    return oss.str();
}

static std::string BuildPendingJson() {
    std::ostringstream oss;
    oss << "{\"pending\":[";
    for (size_t i = 0; i < g_pendingSchools.size(); ++i) {
        if (i > 0) oss << ",";
        const auto& s = g_pendingSchools[i];
        oss << "{"
            << "\"id\":" << s.id << ","
            << "\"name\":\"" << EscapeJson(s.name) << "\","
            << "\"meta\":\"" << EscapeJson(s.meta) << "\","
            << "\"openDate\":\"" << EscapeJson(s.openDate) << "\","
            << "\"description\":\"" << EscapeJson(s.description) << "\","
            << "\"imageUrl\":\"" << EscapeJson(s.imageUrl) << "\","
            << "\"submittedBy\":\"" << EscapeJson(s.submittedBy) << "\""
            << "}";
    }
    oss << "]}";
    return oss.str();
}

static std::string BuildMySubmissionsJson(const std::string& curUser) {
    std::ostringstream oss;
    oss << "{\"items\":[";
    bool first = true;
    for (const auto& s : g_pendingSchools) {
        if (ToLower(s.submittedBy) != ToLower(curUser)) continue;
        if (!first) oss << ",";
        first = false;
        oss << "{"
            << "\"id\":" << s.id << ","
            << "\"name\":\"" << EscapeJson(s.name) << "\","
            << "\"meta\":\"" << EscapeJson(s.meta) << "\","
            << "\"openDate\":\"" << EscapeJson(s.openDate) << "\","
            << "\"description\":\"" << EscapeJson(s.description) << "\","
            << "\"imageUrl\":\"" << EscapeJson(s.imageUrl) << "\","
            << "\"status\":\"Pending\""
            << "}";
    }
    for (const auto& s : g_schools) {
        if (ToLower(s.submittedBy) != ToLower(curUser)) continue;
        if (!first) oss << ",";
        first = false;
        oss << "{"
            << "\"id\":" << s.id << ","
            << "\"name\":\"" << EscapeJson(s.name) << "\","
            << "\"meta\":\"" << EscapeJson(s.meta) << "\","
            << "\"openDate\":\"" << EscapeJson(s.openDate) << "\","
            << "\"description\":\"" << EscapeJson(s.description) << "\","
            << "\"imageUrl\":\"" << EscapeJson(s.imageUrl) << "\","
            << "\"status\":\"Approved\""
            << "}";
    }
    oss << "]}";
    return oss.str();
}

static std::string ReadFileText(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return "";
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

static void SendHttpResponse(SOCKET client, int statusCode, const char* statusText,
    const char* contentType, const std::string& body, const std::string& setCookie = "") {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << statusCode << " " << statusText << "\r\n"
        << "Content-Type: " << contentType << "\r\n"
        << "Content-Length: " << body.size() << "\r\n";
    if (!setCookie.empty()) {
        hdr << "Set-Cookie: " << setCookie << "\r\n";
    }
    hdr << "X-Content-Type-Options: nosniff\r\n"
        << "Connection: close\r\n\r\n";
    std::string raw = hdr.str() + body;
    int sent = 0;
    while (sent < (int)raw.size()) {
        int n = send(client, raw.data() + sent, (int)raw.size() - sent, 0);
        if (n <= 0) break;
        sent += n;
    }
}

static void HandleClient(SOCKET client) {
    std::string raw;
    char buf[8192];
    size_t headerEnd = std::string::npos;
    int contentLength = 0;
    const int MAX_BODY_BYTES = 2 * 1024 * 1024; // 2 MB

    while (true) {
        int n = recv(client, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, n);
        headerEnd = raw.find("\r\n\r\n");
        if (headerEnd != std::string::npos) {
            std::string hdrPart = raw.substr(0, headerEnd);
            std::string lowHdr = ToLower(hdrPart);
            size_t clPos = lowHdr.find("content-length:");
            if (clPos != std::string::npos) {
                size_t eol = lowHdr.find("\r\n", clPos);
                std::string valStr = lowHdr.substr(clPos + 15, eol - (clPos + 15));
                contentLength = std::atoi(valStr.c_str());
            }
            if (contentLength < 0 || contentLength > MAX_BODY_BYTES) {
                SendHttpResponse(client, 413, "Payload Too Large", "application/json; charset=utf-8",
                    "{\"error\":\"Request payload too large.\"}");
                closesocket(client);
                return;
            }
            size_t bodyStart = headerEnd + 4;
            if ((int)(raw.size() - bodyStart) >= contentLength) break;
        }
    }

    if (headerEnd == std::string::npos) {
        closesocket(client);
        return;
    }

    std::string hdrPart = raw.substr(0, headerEnd);
    std::string requestLine = hdrPart.substr(0, hdrPart.find("\r\n"));
    std::string body = raw.substr(headerEnd + 4);
    if ((int)body.size() > contentLength && contentLength >= 0) {
        body.resize(contentLength);
    }

    std::istringstream reqIss(requestLine);
    std::string method;
    std::string target;
    reqIss >> method >> target;

    std::string path = target;
    std::string query = "";
    size_t qmark = target.find('?');
    if (qmark != std::string::npos) {
        path = target.substr(0, qmark);
        query = target.substr(qmark + 1);
    }

    std::lock_guard<std::mutex> lock(g_stateMutex);

    std::string sid = ExtractCookieSid(hdrPart);
    std::string newCookie = "";
    if (sid.empty()) {
        sid = GenerateSessionId();
        newCookie = "OC_SID=" + sid + "; Path=/; HttpOnly; SameSite=Lax";
    }

    std::string curUser, curRole;
    GetActiveIdentity(sid, curUser, curRole);

    if (method == "GET" && (path == "/" || path == "/index.html")) {
        std::string html = ReadFileText("index.html");
        if (html.empty()) {
            SendHttpResponse(client, 404, "Not Found", "text/plain; charset=utf-8",
                "Place index.html next to campus_server.exe", newCookie);
        }
        else {
            SendHttpResponse(client, 200, "OK", "text/html; charset=utf-8", html, newCookie);
        }
    }
    else if (method == "GET" && path == "/api/schools") {
        std::string searchVal = "";
        size_t sp = query.find("q=");
        if (sp != std::string::npos) {
            size_t amp = query.find('&', sp + 2);
            searchVal = UrlDecode(query.substr(sp + 2, amp == std::string::npos ? std::string::npos : amp - (sp + 2)));
        }
        SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
            BuildSchoolsJson(searchVal, curUser, curRole), newCookie);
    }
    else if (method == "GET" && path == "/api/pending-schools") {
        if (curUser.empty() || curRole != "admin") {
            SendHttpResponse(client, 403, "Forbidden", "application/json; charset=utf-8",
                "{\"error\":\"Only admin can view pending campuses.\"}", newCookie);
        }
        else {
            SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8", BuildPendingJson(), newCookie);
        }
    }
    else if (method == "GET" && path == "/api/my-submissions") {
        if (curUser.empty()) {
            SendHttpResponse(client, 401, "Unauthorized", "application/json; charset=utf-8",
                "{\"error\":\"Please log in first.\"}", newCookie);
        }
        else {
            SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                BuildMySubmissionsJson(curUser), newCookie);
        }
    }
    else if (method == "POST" && path == "/api/login") {
        std::string email = Trim(ExtractJsonString(body, "email"));
        std::string pass = ExtractJsonString(body, "password");
        if (email.empty() || pass.empty()) {
            SendHttpResponse(client, 400, "Bad Request", "application/json; charset=utf-8",
                "{\"error\":\"Please enter both email and password.\"}", newCookie);
        }
        else {
            const UserRecord* matched = nullptr;
            for (const auto& u : g_users) {
                if (ToLower(u.email) == ToLower(email) && u.password == pass) {
                    matched = &u;
                    break;
                }
            }
            if (!matched) {
                SendHttpResponse(client, 401, "Unauthorized", "application/json; charset=utf-8",
                    "{\"error\":\"Invalid email or password (check users_db.txt).\"}", newCookie);
            }
            else {
                SetActiveIdentity(sid, matched->email, matched->role);
                SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                    BuildSchoolsJson("", matched->email, matched->role), newCookie);
            }
        }
    }
    else if (method == "POST" && path == "/api/signup") {
        std::string email = Trim(ExtractJsonString(body, "email"));
        std::string pass = ExtractJsonString(body, "password");
        std::string role = "user";

        if (email.empty() || pass.empty()) {
            SendHttpResponse(client, 400, "Bad Request", "application/json; charset=utf-8",
                "{\"error\":\"Please enter both email and password.\"}", newCookie);
        }
        else {
            bool exists = false;
            for (const auto& u : g_users) {
                if (ToLower(u.email) == ToLower(email)) {
                    exists = true;
                    break;
                }
            }
            if (exists) {
                SendHttpResponse(client, 409, "Conflict", "application/json; charset=utf-8",
                    "{\"error\":\"Email already exists in database.\"}", newCookie);
            }
            else {
                g_users.push_back({ email, pass, role });
                SaveUsersDb();
                SetActiveIdentity(sid, email, role);
                SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                    BuildSchoolsJson("", email, role), newCookie);
            }
        }
    }
    else if (method == "POST" && path == "/api/logout") {
        SetActiveIdentity(sid, "", "");
        SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
            BuildSchoolsJson("", "", ""), newCookie);
    }
    else if (method == "POST" && path == "/api/pending-schools") {
        if (curUser.empty()) {
            SendHttpResponse(client, 401, "Unauthorized", "application/json; charset=utf-8",
                "{\"error\":\"Please log in to submit a campus.\"}", newCookie);
        }
        else {
            std::string name = Trim(ExtractJsonString(body, "name"));
            std::string meta = Trim(ExtractJsonString(body, "meta"));
            std::string openDate = Trim(ExtractJsonString(body, "openDate"));
            std::string desc = Trim(ExtractJsonString(body, "description"));
            std::string imgUrl = Trim(ExtractJsonString(body, "imageUrl"));

            if (name.empty() || meta.empty()) {
                SendHttpResponse(client, 400, "Bad Request", "application/json; charset=utf-8",
                    "{\"error\":\"Please enter campus name and city/type.\"}", newCookie);
            }
            else {
                SchoolData s;
                s.id = g_nextSchoolId++;
                s.name = name;
                s.rating = 5.0f;
                s.meta = meta;
                s.openDate = openDate.empty() ? "TBA" : openDate;
                s.description = desc.empty() ? "Open campus visit and info session." : desc;
                s.imageUrl = imgUrl;
                s.submittedBy = curUser;
                g_pendingSchools.push_back(s);
                SaveSchoolsFile(PENDING_DB_FILE, g_pendingSchools);
                SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                    BuildSchoolsJson("", curUser, curRole), newCookie);
            }
        }
    }
    else if (method == "POST" && path == "/api/edit-submission") {
        if (curUser.empty()) {
            SendHttpResponse(client, 401, "Unauthorized", "application/json; charset=utf-8",
                "{\"error\":\"Please log in to edit your submission.\"}", newCookie);
        }
        else {
            int id = ExtractJsonInt(body, "id", -1);
            std::string name = Trim(ExtractJsonString(body, "name"));
            std::string meta = Trim(ExtractJsonString(body, "meta"));
            std::string openDate = Trim(ExtractJsonString(body, "openDate"));
            std::string desc = Trim(ExtractJsonString(body, "description"));
            std::string imgUrl = Trim(ExtractJsonString(body, "imageUrl"));

            if (name.empty() || meta.empty()) {
                SendHttpResponse(client, 400, "Bad Request", "application/json; charset=utf-8",
                    "{\"error\":\"Please enter campus name and city/type.\"}", newCookie);
            }
            else {
                bool updated = false;
                for (auto& p : g_pendingSchools) {
                    if (p.id == id && ToLower(p.submittedBy) == ToLower(curUser)) {
                        p.name = name;
                        p.meta = meta;
                        p.openDate = openDate.empty() ? "TBA" : openDate;
                        p.description = desc.empty() ? "Open campus visit and info session." : desc;
                        p.imageUrl = imgUrl;
                        updated = true;
                        break;
                    }
                }

                if (updated) {
                    SaveSchoolsFile(PENDING_DB_FILE, g_pendingSchools);
                    SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                        "{\"ok\":true,\"message\":\"Updated pending submission.\"}", newCookie);
                }
                else {
                    auto appIt = std::find_if(g_schools.begin(), g_schools.end(),
                        [id, &curUser](const SchoolData& item) {
                            return item.id == id && ToLower(item.submittedBy) == ToLower(curUser);
                        });
                    if (appIt != g_schools.end()) {
                        SchoolData resub = *appIt;
                        resub.id = g_nextSchoolId++;
                        resub.name = name;
                        resub.meta = meta;
                        resub.openDate = openDate.empty() ? "TBA" : openDate;
                        resub.description = desc.empty() ? "Open campus visit and info session." : desc;
                        resub.imageUrl = imgUrl;
                        resub.submittedBy = curUser;
                        g_pendingSchools.push_back(resub);
                        SaveSchoolsFile(PENDING_DB_FILE, g_pendingSchools);
                        SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                            "{\"ok\":true,\"message\":\"Changes saved and sent for Admin approval.\"}", newCookie);
                    }
                    else {
                        SendHttpResponse(client, 403, "Forbidden", "application/json; charset=utf-8",
                            "{\"error\":\"Submission not found or you do not own this item.\"}", newCookie);
                    }
                }
            }
        }
    }
    else if (method == "POST" && path == "/api/delete-submission") {
        if (curUser.empty()) {
            SendHttpResponse(client, 401, "Unauthorized", "application/json; charset=utf-8",
                "{\"error\":\"Please log in first.\"}", newCookie);
        }
        else {
            int id = ExtractJsonInt(body, "id", -1);
            auto pit = std::find_if(g_pendingSchools.begin(), g_pendingSchools.end(),
                [id, &curUser](const SchoolData& item) {
                    return item.id == id && ToLower(item.submittedBy) == ToLower(curUser);
                });
            if (pit != g_pendingSchools.end()) {
                g_pendingSchools.erase(pit);
                SaveSchoolsFile(PENDING_DB_FILE, g_pendingSchools);
                SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                    "{\"ok\":true,\"message\":\"Pending submission deleted.\"}", newCookie);
            }
            else {
                auto sit = std::find_if(g_schools.begin(), g_schools.end(),
                    [id, &curUser](const SchoolData& item) {
                        return item.id == id && ToLower(item.submittedBy) == ToLower(curUser);
                    });
                if (sit != g_schools.end()) {
                    g_schools.erase(sit);
                    SaveSchoolsFile(APPROVED_DB_FILE, g_schools);
                    SaveReviewsDb();
                    SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                        "{\"ok\":true,\"message\":\"Approved submission removed.\"}", newCookie);
                }
                else {
                    SendHttpResponse(client, 404, "Not Found", "application/json; charset=utf-8",
                        "{\"error\":\"Submission not found.\"}", newCookie);
                }
            }
        }
    }
    else if (method == "POST" && path == "/api/edit-pending") {
        if (curUser.empty() || curRole != "admin") {
            SendHttpResponse(client, 403, "Forbidden", "application/json; charset=utf-8",
                "{\"error\":\"Only admin can edit pending campuses.\"}", newCookie);
        }
        else {
            int id = ExtractJsonInt(body, "id", -1);
            std::string name = Trim(ExtractJsonString(body, "name"));
            std::string meta = Trim(ExtractJsonString(body, "meta"));
            std::string openDate = Trim(ExtractJsonString(body, "openDate"));
            std::string desc = Trim(ExtractJsonString(body, "description"));
            std::string imgUrl = Trim(ExtractJsonString(body, "imageUrl"));

            auto it = std::find_if(g_pendingSchools.begin(), g_pendingSchools.end(),
                [id](const SchoolData& item) { return item.id == id; });
            if (it == g_pendingSchools.end()) {
                SendHttpResponse(client, 404, "Not Found", "application/json; charset=utf-8",
                    "{\"error\":\"Pending campus not found.\"}", newCookie);
            }
            else {
                if (!name.empty()) it->name = name;
                if (!meta.empty()) it->meta = meta;
                if (!openDate.empty()) it->openDate = openDate;
                if (!desc.empty()) it->description = desc;
                it->imageUrl = imgUrl;
                SaveSchoolsFile(PENDING_DB_FILE, g_pendingSchools);
                SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                    "{\"ok\":true,\"message\":\"Pending campus updated.\"}", newCookie);
            }
        }
    }
    else if (method == "POST" && path == "/api/approve-school") {
        if (curUser.empty() || curRole != "admin") {
            SendHttpResponse(client, 403, "Forbidden", "application/json; charset=utf-8",
                "{\"error\":\"Only admin can approve or reject campuses.\"}", newCookie);
        }
        else {
            int id = ExtractJsonInt(body, "id", -1);
            std::string action = ToLower(Trim(ExtractJsonString(body, "action")));
            auto it = std::find_if(g_pendingSchools.begin(), g_pendingSchools.end(),
                [id](const SchoolData& item) { return item.id == id; });
            if (it == g_pendingSchools.end()) {
                SendHttpResponse(client, 404, "Not Found", "application/json; charset=utf-8",
                    "{\"error\":\"Pending submission not found.\"}", newCookie);
            }
            else {
                if (action == "approve") {
                    SchoolData approved = *it;
                    g_schools.push_back(approved);
                    g_pendingSchools.erase(it);
                    SaveSchoolsFile(APPROVED_DB_FILE, g_schools);
                    SaveSchoolsFile(PENDING_DB_FILE, g_pendingSchools);
                    SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                        BuildSchoolsJson("", curUser, curRole), newCookie);
                }
                else if (action == "reject") {
                    g_pendingSchools.erase(it);
                    SaveSchoolsFile(PENDING_DB_FILE, g_pendingSchools);
                    SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                        BuildSchoolsJson("", curUser, curRole), newCookie);
                }
                else {
                    SendHttpResponse(client, 400, "Bad Request", "application/json; charset=utf-8",
                        "{\"error\":\"Invalid action.\"}", newCookie);
                }
            }
        }
    }
    else if (method == "POST" && path == "/api/delete-school") {
        if (curUser.empty() || curRole != "admin") {
            SendHttpResponse(client, 403, "Forbidden", "application/json; charset=utf-8",
                "{\"error\":\"Only admin can delete schools.\"}", newCookie);
        }
        else {
            int id = ExtractJsonInt(body, "id", -1);
            auto it = std::find_if(g_schools.begin(), g_schools.end(),
                [id](const SchoolData& item) { return item.id == id; });
            if (it == g_schools.end()) {
                SendHttpResponse(client, 404, "Not Found", "application/json; charset=utf-8",
                    "{\"error\":\"School not found.\"}", newCookie);
            }
            else {
                g_schools.erase(it);
                SaveSchoolsFile(APPROVED_DB_FILE, g_schools);
                SaveReviewsDb();
                SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                    BuildSchoolsJson("", curUser, curRole), newCookie);
            }
        }
    }
    else if (method == "POST" && path == "/api/review") {
        if (curUser.empty()) {
            SendHttpResponse(client, 401, "Unauthorized", "application/json; charset=utf-8",
                "{\"error\":\"Please log in to write a review.\"}", newCookie);
        }
        else {
            int schoolId = ExtractJsonInt(body, "schoolId", -1);
            int stars = (std::max)(1, (std::min)(5, ExtractJsonInt(body, "stars", 5)));
            std::string comment = Trim(ExtractJsonString(body, "comment"));

            if (comment.empty()) {
                SendHttpResponse(client, 400, "Bad Request", "application/json; charset=utf-8",
                    "{\"error\":\"Please enter a review comment.\"}", newCookie);
            }
            else {
                bool found = false;
                for (auto& s : g_schools) {
                    if (s.id == schoolId) {
                        s.reviews.push_back({ curUser, stars, comment });
                        RecalculateRating(s);
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    SendHttpResponse(client, 404, "Not Found", "application/json; charset=utf-8",
                        "{\"error\":\"School not found.\"}", newCookie);
                }
                else {
                    SaveSchoolsFile(APPROVED_DB_FILE, g_schools);
                    SaveReviewsDb();
                    SendHttpResponse(client, 200, "OK", "application/json; charset=utf-8",
                        BuildSchoolsJson("", curUser, curRole), newCookie);
                }
            }
        }
    }
    else {
        SendHttpResponse(client, 404, "Not Found", "application/json; charset=utf-8",
            "{\"error\":\"Endpoint not found.\"}", newCookie);
    }

    closesocket(client);
}

int main() {
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        std::cerr << "WSAStartup failed.\n";
        return 1;
    }

    LoadUsersDb();
    LoadSchoolsFile(APPROVED_DB_FILE, g_schools, true);
    LoadSchoolsFile(PENDING_DB_FILE, g_pendingSchools, false);
    LoadReviewsDb();

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) {
        std::cerr << "socket() failed.\n";
        WSACleanup();
        return 1;
    }

    BOOL reuse = TRUE;
    setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(8080);

    if (bind(listenSock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        std::cerr << "bind() failed on port 8080.\n";
        closesocket(listenSock);
        WSACleanup();
        return 1;
    }

    if (listen(listenSock, SOMAXCONN) == SOCKET_ERROR) {
        std::cerr << "listen() failed.\n";
        closesocket(listenSock);
        WSACleanup();
        return 1;
    }

    std::cout << "OpenCampus server running at http://127.0.0.1:8080\n";

    while (true) {
        SOCKET client = accept(listenSock, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        std::thread(HandleClient, client).detach();
    }

    closesocket(listenSock);
    WSACleanup();
    return 0;
}