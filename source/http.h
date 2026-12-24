#pragma once
#include <string>
#include <vector>

namespace http {

bool init();
void* shareHandle();  // CURLSH* shared connection/TLS cache, or nullptr
void shutdown();

struct Response {
    bool ok = false;     // transport succeeded and status is 2xx
    long status = 0;
    std::string body;
    std::string error;   // human-readable failure reason
};

// get() goes through the PC helper's /get while a proxy is set ("Load through the PC helper"); postJson never does.
Response get(const std::string& url);
void setProxy(const std::string& base);  // helper base URL ("http://ip:port"), or "" for direct
std::string proxyBase();
Response postJson(const std::string& url, const std::string& json);
// Straight there (never the helper), with extra request headers ("Name: value"); a JSON POST when postJsonBody is set.
Response request(const std::string& url, const std::string* postJsonBody, const std::vector<std::string>& headers);
// A form POST (application/x-www-form-urlencoded: "a=1&b=2", values escaped), straight there.
Response postForm(const std::string& url, const std::string& form, const std::vector<std::string>& headers = {});

// Percent-encode one path segment (e.g. a Stremio id such as "tt0903747:1:2").
std::string escape(const std::string& segment);

// A link for the log: its host and what it asks for ("torrentio.example /stream/movie/tt123.json"). An addon's
// settings, keys included, sit in the link's middle: people share their logs, so that part never goes in.
std::string forLog(const std::string& url);

}  // namespace http
