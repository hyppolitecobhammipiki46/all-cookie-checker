// Cookie Checker — sample module
//
// A single, self-contained checker showing the shape every module in the full
// build follows: read a Netscape cookie file, build the Cookie header, call the
// service, decide whether the session is live, and hand back an identity.
//
// Build:
//     g++ -std=c++17 -O2 cookie_checker_sample.cpp -lcurl -o sample
//
// Run:
//     ./sample cookies.txt
//
// The full version ships 28 modules behind the same interface, plus proxy
// rotation, per-account result files, and the Qt interface.

#include <cctype>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <curl/curl.h>

namespace sample {

// ---------------------------------------------------------------------------------
// Result of checking one cookie file against one service.
// ---------------------------------------------------------------------------------

struct Result {
    bool valid = false;         // session is live
    std::string service;
    std::string identity;       // email / username / handle, when the service gives one
    std::string details;        // human readable summary
    std::string error;          // populated when the request itself failed
};

// ---------------------------------------------------------------------------------
// Cookie file parsing.
// ---------------------------------------------------------------------------------

struct CookieRow {
    std::string domain;
    std::string name;
    std::string value;
};

static std::vector<std::string> Split(const std::string& text, char separator) {
    std::vector<std::string> out;
    std::string field;
    std::istringstream stream(text);
    while (std::getline(stream, field, separator)) {
        out.push_back(field);
    }
    return out;
}

static std::string Trim(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return text.substr(begin, end - begin);
}

// Netscape cookie files are tab separated:
//   domain  flag  path  secure  expiry  name  value
// Some exports use a plain "a=b; c=d" Cookie header instead, so handle both.
static std::vector<CookieRow> ParseCookieFile(const std::string& path) {
    std::vector<CookieRow> rows;

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return rows;
    }

    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }

        const std::vector<std::string> fields = Split(line, '\t');
        if (fields.size() >= 7) {
            rows.push_back({Trim(fields[0]), Trim(fields[5]), Trim(fields[6])});
            continue;
        }

        for (const std::string& pair : Split(line, ';')) {
            const std::size_t equals = pair.find('=');
            if (equals == std::string::npos) {
                continue;
            }
            rows.push_back({"", Trim(pair.substr(0, equals)), Trim(pair.substr(equals + 1))});
        }
    }

    return rows;
}

// Joins every cookie the service cares about into one header value.
static std::string CookieHeader(const std::vector<CookieRow>& rows,
                                const std::string& domain_filter) {
    std::ostringstream header;
    bool first = true;
    for (const CookieRow& row : rows) {
        if (row.name.empty()) {
            continue;
        }
        if (!domain_filter.empty() && !row.domain.empty()) {
            if (row.domain.find(domain_filter) == std::string::npos) {
                continue;
            }
        }
        if (!first) {
            header << "; ";
        }
        header << row.name << '=' << row.value;
        first = false;
    }
    return header.str();
}

// ---------------------------------------------------------------------------------
// HTTP.
// ---------------------------------------------------------------------------------

static std::size_t OnWrite(char* data, std::size_t size, std::size_t count, void* user) {
    std::string* buffer = static_cast<std::string*>(user);
    buffer->append(data, size * count);
    return size * count;
}

struct HttpReply {
    long status = 0;
    std::string body;
};

static HttpReply Get(const std::string& url, const std::string& cookie_header,
                     const std::string& user_agent) {
    HttpReply reply;

    CURL* curl = curl_easy_init();
    if (curl == nullptr) {
        return reply;
    }

    curl_slist* headers = nullptr;
    if (!cookie_header.empty()) {
        headers = curl_slist_append(headers, ("Cookie: " + cookie_header).c_str());
    }
    headers = curl_slist_append(headers, "Accept: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.empty() ? "Mozilla/5.0" : user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, OnWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply.body);

    const CURLcode code = curl_easy_perform(curl);
    if (code == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &reply.status);
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return reply;
}

// ---------------------------------------------------------------------------------
// JSON. Small enough to read by eye; the full build uses a proper parser.
// ---------------------------------------------------------------------------------

// Returns the raw value for a key, without the surrounding quotes on strings.
static std::string JsonField(const std::string& body, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    std::size_t at = body.find(needle);
    if (at == std::string::npos) {
        return {};
    }
    at = body.find(':', at + needle.size());
    if (at == std::string::npos) {
        return {};
    }
    ++at;
    while (at < body.size() && std::isspace(static_cast<unsigned char>(body[at]))) {
        ++at;
    }
    if (at >= body.size()) {
        return {};
    }

    if (body[at] == '"') {
        const std::size_t end = body.find('"', at + 1);
        if (end == std::string::npos) {
            return {};
        }
        return body.substr(at + 1, end - at - 1);
    }

    const std::size_t end = body.find_first_of(",}", at);
    return Trim(body.substr(at, end == std::string::npos ? std::string::npos : end - at));
}

// ---------------------------------------------------------------------------------
// The module itself.
// ---------------------------------------------------------------------------------

// Spotify answers /v1/me only for a live bearer token, so a 200 carrying an
// account id means the session is real. A 401 with anything else is a dead
// cookie. The point of checking the body too is that a 200 with `{}` would
// otherwise read as success.
static Result CheckSpotify(const std::vector<CookieRow>& rows) {
    Result result;
    result.service = "Spotify";

    const std::string header = CookieHeader(rows, "spotify.com");
    if (header.empty()) {
        result.error = "no_spotify_cookies";
        result.details = "no spotify.com cookies in this file";
        return result;
    }

    const HttpReply reply = Get("https://api.spotify.com/v1/me", header, "");
    if (reply.status == 0) {
        result.error = "request_failed";
        result.details = "could not reach spotify";
        return result;
    }

    if (reply.status != 200) {
        result.error = "http_" + std::to_string(reply.status);
        result.details = "spotify rejected the session";
        return result;
    }

    const std::string id = JsonField(reply.body, "id");
    const std::string email = JsonField(reply.body, "email");

    if (id.empty() && email.empty()) {
        result.error = "no_account_data";
        result.details = "200 but no account fields";
        return result;
    }

    result.valid = true;
    result.identity = email.empty() ? id : email;
    result.details = "country=" + JsonField(reply.body, "country") +
                     " product=" + JsonField(reply.body, "product");
    return result;
}

}  // namespace sample

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: " << argv[0] << " <cookies.txt>\n";
        return 2;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    const std::vector<sample::CookieRow> rows = sample::ParseCookieFile(argv[1]);
    std::cout << "parsed " << rows.size() << " cookies\n";

    const sample::Result result = sample::CheckSpotify(rows);
    std::cout << "service:  " << result.service << "\n"
              << "valid:    " << (result.valid ? "yes" : "no") << "\n"
              << "identity: " << (result.identity.empty() ? "-" : result.identity) << "\n"
              << "details:  " << result.details << "\n";
    if (!result.error.empty()) {
        std::cout << "error:    " << result.error << "\n";
    }

    curl_global_cleanup();
    return result.valid ? 0 : 1;
}
