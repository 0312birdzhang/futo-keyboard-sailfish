/*
 * FUTO Keyboard for Sailfish OS - Chinese (Pinyin) composition engine
 *
 * A small standalone worker spawned by futo-keyboard-helper. It wraps
 * libgooglepinyin (the same decoder used by harbour-souniaoime) and speaks a
 * line-based text protocol on stdin/stdout, mirroring futo-keyboard-engine:
 *
 *   SEARCH\t<code>            -> OK\t["cand0","cand1",...]
 *   CHOOSE\t<index>           -> OK\t["remaining",...]   (fix candidate, continue)
 *   PREDICT\t<history>        -> OK\t["word0","word1",...]   (联想)
 *   RESET                    -> OK
 *
 * where <code> is a pinyin spelling string (e.g. "nihao") and candidates are
 * UTF-8 JSON strings.
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "pinyinime.h"

namespace ime_pinyin {
// Forward declarations of the C decoder API (also in pinyinime.h).
extern bool im_open_decoder(const char *fn_sys_dict, const char *fn_usr_dict);
extern void im_close_decoder();
extern void im_set_max_lens(size_t max_sps_len, size_t max_hzs_len);
extern size_t im_search(const char *sps_buf, size_t sps_len);
extern void im_reset_search();
extern char16 *im_get_candidate(size_t cand_id, char16 *cand_str, size_t max_len);
extern size_t im_choose(size_t cand_id);
extern size_t im_get_predicts(const char16 *his_buf,
                              char16 (*&pre_buf)[kMaxPredictSize + 1]);
extern void im_init_user_dictionary(const char *fn_usr_dict);
}

using namespace ime_pinyin;

static std::string gSysDict;
static std::string gUsrDict;

// UTF-16 (host endianness, as used by libgooglepinyin char16) -> UTF-8.
static std::string utf16ToUtf8(const char16 *src, size_t len) {
    std::string out;
    for (size_t i = 0; i < len; ++i) {
        uint32_t cp = static_cast<uint32_t>(src[i]);
        // Handle surrogate pairs (basic support).
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            uint32_t lo = static_cast<uint32_t>(src[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

// UTF-8 -> UTF-16 (host endianness), using libgooglepinyin's char16 type.
static std::vector<char16> utf8ToUtf16(const std::string &src) {
    std::vector<char16> out;
    size_t i = 0;
    while (i < src.size()) {
        uint8_t b = static_cast<uint8_t>(src[i]);
        uint32_t cp = 0;
        int extra = 0;
        if (b < 0x80) {
            cp = b;
        } else if ((b & 0xE0) == 0xC0) {
            cp = b & 0x1F;
            extra = 1;
        } else if ((b & 0xF0) == 0xE0) {
            cp = b & 0x0F;
            extra = 2;
        } else if ((b & 0xF8) == 0xF0) {
            cp = b & 0x07;
            extra = 3;
        }
        for (int e = 0; e < extra && i + 1 < src.size(); ++e) {
            cp = (cp << 6) | (static_cast<uint8_t>(src[++i]) & 0x3F);
        }
        ++i;
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<char16>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16>(0xDC00 + (cp & 0x3FF)));
        }
    }
    out.push_back(0);
    return out;
}

static std::string escapeJson(const std::string &input) {
    std::string out;
    for (unsigned char c : input) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

static std::string collectCandidates(size_t count, size_t limit) {
    if (limit == 0 || limit > count) {
        limit = count;
    }
    std::vector<std::string> words;
    words.reserve(limit);
    std::vector<char16> buf(kMaxSearchSteps + 1, 0);
    for (size_t i = 0; i < limit; ++i) {
        char16 *res = im_get_candidate(i, buf.data(), buf.size() - 1);
        if (!res) {
            continue;
        }
        size_t len = 0;
        while (len < buf.size() && buf[len]) {
            ++len;
        }
        words.push_back(utf16ToUtf8(buf.data(), len));
    }
    std::string json = "OK\t[";
    for (size_t i = 0; i < words.size(); ++i) {
        if (i) {
            json += ',';
        }
        json += '"';
        json += escapeJson(words[i]);
        json += '"';
    }
    json += "]\n";
    return json;
}

static void printCandidates(size_t count, size_t limit) {
    std::cout << collectCandidates(count, limit);
    std::cout.flush();
}

static std::string handleSearch(const std::string &code, size_t limit) {
    im_reset_search();
    size_t count = im_search(code.c_str(), code.size());
    std::cout << collectCandidates(count, limit);
    std::cout.flush();
    return "";
}

static std::string handleChoose(size_t index, size_t limit) {
    size_t count = im_choose(index);
    std::cout << collectCandidates(count, limit);
    std::cout.flush();
    return "";
}

static std::string handlePredict(const std::string &history, size_t limit) {
    std::vector<char16> h = utf8ToUtf16(history);
    char16 (*preBuf)[kMaxPredictSize + 1] = nullptr;
    size_t count = im_get_predicts(h.data(), preBuf);
    std::vector<std::string> words;
    words.reserve(count);
    for (size_t i = 0; i < count && i < limit; ++i) {
        const char16 *p = preBuf[i];
        size_t len = 0;
        while (len < kMaxPredictSize + 1 && p[len]) {
            ++len;
        }
        words.push_back(utf16ToUtf8(p, len));
    }
    std::string json = "OK\t[";
    for (size_t i = 0; i < words.size(); ++i) {
        if (i) {
            json += ',';
        }
        json += '"';
        json += escapeJson(words[i]);
        json += '"';
    }
    json += "]\n";
    std::cout << json;
    std::cout.flush();
    return "";
}

static void usage() {
    std::cerr
        << "usage: futo-keyboard-chinese --sysdict PATH --usrdict PATH\n";
}

int main(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--sysdict") == 0) {
            gSysDict = argv[++i];
        } else if (std::strcmp(argv[i], "--usrdict") == 0) {
            gUsrDict = argv[++i];
        }
    }
    if (gSysDict.empty()) {
        usage();
        return 2;
    }

    if (gUsrDict.empty()) {
        gUsrDict = "/home/defaultuser/.config/futo-keyboard-sailfish/pinyin/usr_dict.dat";
    }

    if (!im_open_decoder(gSysDict.c_str(), gUsrDict.c_str())) {
        // Try again with an empty user dict (libgooglepinyin initialises it).
        std::cerr << "ERROR\tcannot open decoder: " << gSysDict << std::endl;
        return 1;
    }
    im_set_max_lens(kMaxSearchSteps, kMaxSearchSteps);

    const size_t kDefaultLimit = 20;

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) {
            continue;
        }
        size_t tab1 = line.find('\t');
        std::string cmd = (tab1 == std::string::npos) ? line : line.substr(0, tab1);
        std::string rest = (tab1 == std::string::npos) ? "" : line.substr(tab1 + 1);

        if (cmd == "SEARCH") {
            size_t tab2 = rest.find('\t');
            std::string code = (tab2 == std::string::npos) ? rest : rest.substr(0, tab2);
            size_t limit = kDefaultLimit;
            if (tab2 != std::string::npos) {
                limit = static_cast<size_t>(std::strtoul(rest.substr(tab2 + 1).c_str(), nullptr, 10));
            }
            handleSearch(code, limit);
        } else if (cmd == "CHOOSE") {
            size_t index = static_cast<size_t>(std::strtoul(rest.c_str(), nullptr, 10));
            handleChoose(index, kDefaultLimit);
        } else if (cmd == "PREDICT") {
            size_t tab2 = rest.find('\t');
            std::string hist = (tab2 == std::string::npos) ? rest : rest.substr(0, tab2);
            size_t limit = kDefaultLimit;
            if (tab2 != std::string::npos) {
                limit = static_cast<size_t>(std::strtoul(rest.substr(tab2 + 1).c_str(), nullptr, 10));
            }
            handlePredict(hist, limit);
        } else if (cmd == "RESET") {
            im_reset_search();
            std::cout << "OK\n";
            std::cout.flush();
        } else {
            std::cout << "ERROR\tunknown command: " << cmd << std::endl;
            std::cout.flush();
        }
    }

    im_close_decoder();
    return 0;
}
