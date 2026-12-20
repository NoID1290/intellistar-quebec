#include "weather_service.hpp"
#include "http_client.hpp"
#include "text_renderer.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <sstream>
#include <unordered_set>

namespace {

constexpr double kPi = 3.14159265358979323846;

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') a++;
    while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
    return s.substr(a, b - a);
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c += 32;
    return s;
}

void appendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool isValidUtf8(const std::string& s) {
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        if (c < 0x80) {
            i += 1;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= n || (static_cast<uint8_t>(s[i + 1]) & 0xC0) != 0x80) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= n || (static_cast<uint8_t>(s[i + 1]) & 0xC0) != 0x80 ||
                (static_cast<uint8_t>(s[i + 2]) & 0xC0) != 0x80) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= n || (static_cast<uint8_t>(s[i + 1]) & 0xC0) != 0x80 ||
                (static_cast<uint8_t>(s[i + 2]) & 0xC0) != 0x80 ||
                (static_cast<uint8_t>(s[i + 3]) & 0xC0) != 0x80) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::string ensureUtf8FromXml(const std::string& raw) {
    std::string head = toLowerAscii(raw.substr(0, std::min<size_t>(raw.size(), 256)));
    bool declaredLatin1 = (head.find("iso-8859-1") != std::string::npos ||
                           head.find("latin1") != std::string::npos ||
                           head.find("windows-1252") != std::string::npos ||
                           head.find("cp1252") != std::string::npos);
    if (!declaredLatin1 && isValidUtf8(raw)) return raw;

    // Transcode ISO-8859-1 / Windows-1252 bytes to UTF-8
    static const uint32_t kWin1252[32] = {
        0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
        0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
        0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
        0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178
    };
    std::string out;
    out.reserve(raw.size() + raw.size() / 8);
    for (unsigned char b : raw) {
        if (b < 0x80) {
            out.push_back(static_cast<char>(b));
        } else if (b < 0xA0) {
            appendUtf8Codepoint(out, kWin1252[b - 0x80]);
        } else {
            appendUtf8Codepoint(out, static_cast<uint32_t>(b));
        }
    }
    return out;
}

std::string decodeHtmlEntities(const std::string& in) {
    static const std::pair<const char*, const char*> kNamed[] = {
        {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"},
        {"nbsp", " "}, {"ndash", "–"}, {"mdash", "—"}, {"laquo", "«"}, {"raquo", "»"},
        {"lsquo", "‘"}, {"rsquo", "’"}, {"ldquo", "“"}, {"rdquo", "”"}, {"deg", "°"},
        {"eacute", "é"}, {"egrave", "è"}, {"ecirc", "ê"}, {"euml", "ë"},
        {"agrave", "à"}, {"acirc", "â"}, {"ccedil", "ç"}, {"ocirc", "ô"},
        {"ugrave", "ù"}, {"ucirc", "û"}, {"icirc", "î"}, {"iuml", "ï"}, {"oelig", "œ"},
        {"Eacute", "É"}, {"Egrave", "È"}, {"Ecirc", "Ê"}, {"Agrave", "À"},
        {"Acirc", "Â"}, {"Ccedil", "Ç"}, {"Ocirc", "Ô"}, {"Ugrave", "Ù"}, {"Ucirc", "Û"}
    };
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '&') {
            size_t semi = in.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 12) {
                std::string ent = in.substr(i + 1, semi - i - 1);
                bool replaced = false;
                if (!ent.empty() && ent[0] == '#') {
                    uint32_t cp = 0;
                    char* endp = nullptr;
                    if (ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                        cp = static_cast<uint32_t>(std::strtoul(ent.c_str() + 2, &endp, 16));
                    } else if (ent.size() > 1) {
                        cp = static_cast<uint32_t>(std::strtoul(ent.c_str() + 1, &endp, 10));
                    }
                    if (endp && *endp == '\0' && cp > 0 && cp <= 0x10FFFF) {
                        appendUtf8Codepoint(out, cp);
                        replaced = true;
                    }
                } else {
                    for (const auto& [name, val] : kNamed) {
                        if (ent == name) {
                            out += val;
                            replaced = true;
                            break;
                        }
                    }
                }
                if (replaced) {
                    i = semi;
                    continue;
                }
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string cleanFeedText(std::string s) {
    // Unwrap CDATA if present
    size_t cdataStart = s.find("<![CDATA[");
    while (cdataStart != std::string::npos) {
        size_t cdataEnd = s.find("]]>", cdataStart + 9);
        if (cdataEnd == std::string::npos) break;
        s.replace(cdataEnd, 3, "");
        s.replace(cdataStart, 9, "");
        cdataStart = s.find("<![CDATA[", cdataStart);
    }

    // Decode first in case HTML tags are entity-encoded inside RSS descriptions
    s = decodeHtmlEntities(s);

    // Strip HTML tags, converting <br> / </p> / </li> to readable separators
    std::string stripped;
    stripped.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '<') {
            size_t gt = s.find('>', i + 1);
            if (gt != std::string::npos && gt - i < 80) {
                std::string tag = toLowerAscii(trim(s.substr(i + 1, gt - i - 1)));
                if (tag.rfind("br", 0) == 0 || tag == "/p" || tag == "/li" || tag == "/div") {
                    stripped += " — ";
                } else {
                    stripped.push_back(' ');
                }
                i = gt;
                continue;
            }
        }
        if (s[i] == '\n') {
            stripped += " — ";
        } else if (s[i] == '\r' || s[i] == '\t') {
            stripped.push_back(' ');
        } else {
            stripped.push_back(s[i]);
        }
    }

    // Second pass entity decode if needed, then collapse whitespace & redundant dashes
    stripped = decodeHtmlEntities(stripped);
    std::string collapsed;
    collapsed.reserve(stripped.size());
    bool prevSpace = true;
    for (size_t i = 0; i < stripped.size(); ++i) {
        unsigned char ch = static_cast<unsigned char>(stripped[i]);
        if (ch <= ' ') {
            if (!prevSpace) {
                collapsed.push_back(' ');
                prevSpace = true;
            }
        } else {
            collapsed.push_back(stripped[i]);
            prevSpace = false;
        }
    }
    collapsed = trim(collapsed);

    // Collapse repeated " —  — " into single " — "
    const std::string dashSep = " — ";
    size_t pos = 0;
    while ((pos = collapsed.find("— —", pos)) != std::string::npos) {
        collapsed.replace(pos, std::string("— —").size(), "—");
    }
    while (collapsed.rfind("— ", 0) == 0) collapsed = trim(collapsed.substr(std::string("— ").size()));
    while (collapsed.size() >= dashSep.size() &&
           collapsed.compare(collapsed.size() - dashSep.size(), dashSep.size(), dashSep) == 0) {
        collapsed = trim(collapsed.substr(0, collapsed.size() - dashSep.size()));
    }
    return collapsed;
}

std::string truncateUtf8(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    // Back up to UTF-8 lead byte boundary
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    // Prefer breaking on a space near the end
    size_t sp = s.rfind(' ', cut);
    if (sp != std::string::npos && sp + 32 >= cut) cut = sp;
    return trim(s.substr(0, cut)) + "...";
}

bool extractXmlTag(const std::string& xml, const std::string& lowerXml,
                   const std::string& tagLower, size_t searchFrom,
                   std::string& outInner, size_t& outAfterClose) {
    std::string openNeedle = "<" + tagLower;
    size_t pos = searchFrom;
    while (pos < lowerXml.size()) {
        size_t openPos = lowerXml.find(openNeedle, pos);
        if (openPos == std::string::npos) return false;
        size_t afterName = openPos + openNeedle.size();
        if (afterName >= lowerXml.size()) return false;
        char nextCh = lowerXml[afterName];
        if (nextCh != '>' && nextCh != ' ' && nextCh != '\t' && nextCh != '\r' && nextCh != '\n' && nextCh != '/') {
            pos = afterName;
            continue;
        }
        size_t gt = lowerXml.find('>', afterName);
        if (gt == std::string::npos) return false;
        if (gt > afterName && lowerXml[gt - 1] == '/') {
            outInner.clear();
            outAfterClose = gt + 1;
            return true;
        }
        std::string closeNeedle = "</" + tagLower + ">";
        size_t closePos = lowerXml.find(closeNeedle, gt + 1);
        if (closePos == std::string::npos) return false;
        outInner = xml.substr(gt + 1, closePos - (gt + 1));
        outAfterClose = closePos + closeNeedle.size();
        return true;
    }
    return false;
}

std::vector<std::string> parseRssCirculationItems(const std::string& xml) {
    std::vector<std::string> items;
    std::unordered_set<std::string> seen;
    std::string lowerXml = toLowerAscii(xml);
    size_t pos = 0;
    while (pos < xml.size() && items.size() < 40) {
        std::string itemInner;
        size_t nextPos = 0;
        if (!extractXmlTag(xml, lowerXml, "item", pos, itemInner, nextPos)) break;
        pos = nextPos;

        std::string lowerItem = toLowerAscii(itemInner);
        std::string rawTitle, rawDesc;
        size_t tmp = 0;
        extractXmlTag(itemInner, lowerItem, "title", 0, rawTitle, tmp);
        extractXmlTag(itemInner, lowerItem, "description", 0, rawDesc, tmp);

        std::string title = cleanFeedText(rawTitle);
        std::string desc = cleanFeedText(rawDesc);
        std::string line;
        if (!title.empty() && !desc.empty()) {
            if (toLowerAscii(desc).rfind(toLowerAscii(title), 0) == 0) {
                line = desc;
            } else {
                line = title + " — " + desc;
            }
        } else if (!title.empty()) {
            line = title;
        } else {
            line = desc;
        }
        line = truncateUtf8(line, 240);
        if (!line.empty() && seen.insert(line).second) {
            items.push_back(std::move(line));
        }
    }
    return items;
}

std::string parseQueryParam(const std::string& url, const std::string& keyLower) {
    size_t q = url.find('?');
    if (q == std::string::npos) return "";
    std::string qs = url.substr(q + 1);
    size_t start = 0;
    while (start < qs.size()) {
        size_t amp = qs.find('&', start);
        if (amp == std::string::npos) amp = qs.size();
        std::string pair = qs.substr(start, amp - start);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            if (toLowerAscii(pair.substr(0, eq)) == keyLower) {
                return pair.substr(eq + 1);
            }
        }
        start = amp + 1;
    }
    return "";
}

std::string formatQcRouteLabel(const std::string& routeNum) {
    std::string r = trim(routeNum);
    if (r.empty()) return "";
    int n = std::atoi(r.c_str());
    if ((n > 0 && n < 100) || n >= 400 || n == 136) {
        return "A-" + r;
    }
    return "R-" + r;
}

bool isMtmdDateExpired(const std::string& dateStr) {
    if (dateStr.empty()) return false;
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    if (std::sscanf(dateStr.c_str(), "%d/%d/%d %d:%d:%d", &y, &mo, &d, &hh, &mm, &ss) < 3) {
        return false;
    }
    struct tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = hh;
    t.tm_min = mm;
    t.tm_sec = ss;
    t.tm_isdst = -1;
    time_t finTs = std::mktime(&t);
    if (finTs == static_cast<time_t>(-1)) return false;
    return finTs < std::time(nullptr);
}

double cardinalToDeg(const std::string& dirRaw) {
    std::string d = TextRenderer::toUpperFr(trim(dirRaw));
    static const std::pair<const char*, double> kMap[] = {
        {"N", 0}, {"NNE", 22.5}, {"NE", 45}, {"ENE", 67.5},
        {"E", 90}, {"ESE", 112.5}, {"SE", 135}, {"SSE", 157.5},
        {"S", 180}, {"SSW", 202.5}, {"SSO", 202.5}, {"SW", 225}, {"SO", 225},
        {"WSW", 247.5}, {"OSO", 247.5}, {"W", 270}, {"O", 270},
        {"WNW", 292.5}, {"ONO", 292.5}, {"NW", 315}, {"NO", 315},
        {"NNW", 337.5}, {"NNO", 337.5}, {"CALM", 0}, {"CALME", 0}
    };
    for (const auto& [k, v] : kMap) {
        if (d == k) return v;
    }
    return 240.0;
}

int convertTempC(double c, bool metric) {
    return metric ? static_cast<int>(std::llround(c))
                  : static_cast<int>(std::llround(c * 9.0 / 5.0 + 32.0));
}

int convertSpeedKmh(double kmh, bool metric) {
    return metric ? static_cast<int>(std::llround(kmh))
                  : static_cast<int>(std::llround(kmh * 0.621371));
}

std::string getBiStr(const json::Value& obj, const std::string& def = "") {
    if (obj.isString()) return obj.str;
    if (!obj.isObject()) return def;
    if (obj.has("fr") && obj.get("fr").isString() && !obj.get("fr").str.empty()) return obj.get("fr").str;
    if (obj.has("en") && obj.get("en").isString() && !obj.get("en").str.empty()) return obj.get("en").str;
    return def;
}

bool getBiNum(const json::Value& obj, double& out) {
    if (obj.isNumber()) { out = obj.num; return true; }
    if (obj.isString() && !obj.str.empty()) {
        char* end = nullptr;
        double v = std::strtod(obj.str.c_str(), &end);
        if (end && end != obj.str.c_str()) { out = v; return true; }
    }
    if (obj.isObject()) {
        if (obj.has("fr") && !obj.get("fr").isNull()) return getBiNum(obj.get("fr"), out);
        if (obj.has("en") && !obj.get("en").isNull()) return getBiNum(obj.get("en"), out);
    }
    return false;
}

std::string extractTimeHHMM(const std::string& iso) {
    // Parse ISO timestamp "2026-12-15T12:25:00Z" or local "2026-12-15T07:25:00-05:00"
    auto tPos = iso.find('T');
    if (tPos == std::string::npos || tPos + 5 >= iso.size()) return "--:--";
    int hh = std::atoi(iso.substr(tPos + 1, 2).c_str());
    int mm = std::atoi(iso.substr(tPos + 4, 2).c_str());
    // If UTC ('Z'), convert to local time
    if (!iso.empty() && iso.back() == 'Z') {
        struct tm tmUtc{};
        if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d",
                        &tmUtc.tm_year, &tmUtc.tm_mon, &tmUtc.tm_mday,
                        &tmUtc.tm_hour, &tmUtc.tm_min, &tmUtc.tm_sec) >= 5) {
            tmUtc.tm_year -= 1900;
            tmUtc.tm_mon -= 1;
            time_t utcT = timegm(&tmUtc);
            struct tm loc{};
            localtime_r(&utcT, &loc);
            hh = loc.tm_hour;
            mm = loc.tm_min;
        }
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d:%02d", hh, mm);
    return std::string(buf);
}

int64_t parseIsoEpochMs(const std::string& iso) {
    if (iso.size() < 19) return 0;
    struct tm tmVal{};
    if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d",
                    &tmVal.tm_year, &tmVal.tm_mon, &tmVal.tm_mday,
                    &tmVal.tm_hour, &tmVal.tm_min, &tmVal.tm_sec) < 6) {
        return 0;
    }
    tmVal.tm_year -= 1900;
    tmVal.tm_mon -= 1;
    time_t t = timegm(&tmVal);
    // Adjust if explicit +/-HH:MM offset at end
    if (iso.size() >= 25 && (iso[19] == '+' || iso[19] == '-')) {
        int oh = std::atoi(iso.substr(20, 2).c_str());
        int om = std::atoi(iso.substr(23, 2).c_str());
        int offSec = (oh * 3600 + om * 60) * (iso[19] == '+' ? 1 : -1);
        t -= offSec;
    }
    return static_cast<int64_t>(t) * 1000LL;
}

std::string frenchDayShort(int wday) {
    static const char* kDays[] = {"DIM", "LUN", "MAR", "MER", "JEU", "VEN", "SAM"};
    return kDays[((wday % 7) + 7) % 7];
}

std::string frenchDayFull(int wday) {
    static const char* kDays[] = {"Dimanche", "Lundi", "Mardi", "Mercredi", "Jeudi", "Vendredi", "Samedi"};
    return kDays[((wday % 7) + 7) % 7];
}

std::string frenchMonthFull(int mon0) {
    static const char* kMonths[] = {
        "janvier", "février", "mars", "avril", "mai", "juin",
        "juillet", "août", "septembre", "octobre", "novembre", "décembre"
    };
    return kMonths[((mon0 % 12) + 12) % 12];
}

std::string mapDayNameShortFr(const std::string& periodFr) {
    std::string lo = TextRenderer::toLowerFr(periodFr);
    if (lo.find("dimanche") != std::string::npos || lo.find("sunday") != std::string::npos) return "DIM";
    if (lo.find("lundi") != std::string::npos || lo.find("monday") != std::string::npos) return "LUN";
    if (lo.find("mardi") != std::string::npos || lo.find("tuesday") != std::string::npos) return "MAR";
    if (lo.find("mercredi") != std::string::npos || lo.find("wednesday") != std::string::npos) return "MER";
    if (lo.find("jeudi") != std::string::npos || lo.find("thursday") != std::string::npos) return "JEU";
    if (lo.find("vendredi") != std::string::npos || lo.find("friday") != std::string::npos) return "VEN";
    if (lo.find("samedi") != std::string::npos || lo.find("saturday") != std::string::npos) return "SAM";
    return "";
}

GeoRing makeSyntheticPolygon(double lat, double lon, double rDeg = 0.28) {
    GeoRing ring;
    for (int i = 0; i <= 12; ++i) {
        double a = (i / 12.0) * 2.0 * kPi;
        double jitter = 0.85 + 0.25 * std::sin(a * 3.0 + lat);
        ring.lonLat.push_back({lon + std::cos(a) * rDeg * 1.35 * jitter,
                               lat + std::sin(a) * rDeg * jitter});
    }
    return ring;
}

bool alertsDiffer(const std::vector<WeatherAlert>& a, const std::vector<WeatherAlert>& b) {
    if (a.size() != b.size()) return true;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].key != b[i].key ||
            a[i].name != b[i].name ||
            a[i].area != b[i].area ||
            a[i].isTest != b[i].isTest ||
            a[i].severe != b[i].severe ||
            a[i].color != b[i].color) {
            return true;
        }
    }
    return false;
}

int wmoCodeToTwcIcon(int code, bool isNight) {
    switch (code) {
        case 0: return isNight ? 3100 : 3200; // Clear / Sunny
        case 1: return isNight ? 3300 : 3400; // Mostly clear / Mostly sunny
        case 2: return isNight ? 2900 : 3000; // Partly cloudy
        case 3: return 2600;                  // Cloudy / Overcast
        case 45: case 48: return 2000;        // Fog
        case 51: case 53: case 55: return 900;// Drizzle
        case 56: case 57: return 1000;        // Freezing drizzle
        case 61: case 63: return 1100;        // Light/moderate rain
        case 65: return 1200;                 // Heavy rain
        case 66: case 67: return 1000;        // Freezing rain
        case 71: case 77: return 1400;        // Light snow / snow grains
        case 73: case 75: return 1600;        // Snow / heavy snow
        case 80: case 81: return 1100;        // Rain showers
        case 82: return 1200;                 // Heavy rain showers
        case 85: return 1400;                 // Light snow showers
        case 86: return 1600;                 // Heavy snow showers
        case 95: return 400;                  // Thunderstorm
        case 96: case 99: return 402;         // Thunderstorm with hail
        default: return isNight ? 2900 : 3000;
    }
}

std::string wmoCodeToConditionFr(int code, bool isNight) {
    switch (code) {
        case 0: return isNight ? "Dégagé" : "Ensoleillé";
        case 1: return isNight ? "Généralement dégagé" : "Généralement ensoleillé";
        case 2: return "Partiellement nuageux";
        case 3: return "Nuageux";
        case 45: case 48: return "Brouillard";
        case 51: case 53: case 55: return "Bruine";
        case 56: case 57: return "Bruine verglaçante";
        case 61: return "Pluie faible";
        case 63: return "Pluie";
        case 65: return "Forte pluie";
        case 66: case 67: return "Pluie verglaçante";
        case 71: case 77: return "Neige faible";
        case 73: return "Neige";
        case 75: return "Forte neige";
        case 80: case 81: case 82: return "Averses";
        case 85: case 86: return "Averses de neige";
        case 95: return "Orages";
        case 96: case 99: return "Orages avec grêle";
        default: return "Nuageux";
    }
}

std::string degToFrenchCardinal(double deg) {
    static const char* kDirs[16] = {
        "N", "NNE", "NE", "ENE", "E", "ESE", "SE", "SSE",
        "S", "SSO", "SO", "OSO", "O", "ONO", "NO", "NNO"
    };
    double norm = std::fmod(deg, 360.0);
    if (norm < 0.0) norm += 360.0;
    int idx = static_cast<int>(std::floor((norm + 11.25) / 22.5)) % 16;
    return kDirs[idx];
}

std::string coordKey(double lat, double lon) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.3f,%.3f", lat, lon);
    return std::string(buf);
}

int isoDateToWeekday(const std::string& ymd) {
    int y = 0, m = 0, d = 0;
    if (std::sscanf(ymd.c_str(), "%d-%d-%d", &y, &m, &d) == 3) {
        struct tm t{};
        t.tm_year = y - 1900;
        t.tm_mon = m - 1;
        t.tm_mday = d;
        t.tm_hour = 12;
        t.tm_isdst = -1;
        if (std::mktime(&t) != static_cast<time_t>(-1)) {
            return t.tm_wday;
        }
    }
    time_t now = std::time(nullptr);
    struct tm loc{};
    localtime_r(&now, &loc);
    return loc.tm_wday;
}

bool pointInRing(double lon, double lat, const GeoRing& ring) {
    bool inside = false;
    const auto& pts = ring.lonLat;
    size_t n = pts.size();
    if (n < 3) return false;
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        double xi = pts[i].first, yi = pts[i].second;
        double xj = pts[j].first, yj = pts[j].second;
        bool intersect = ((yi > lat) != (yj > lat)) &&
                         (lon < (xj - xi) * (lat - yi) / ((yj - yi) + 1e-12) + xi);
        if (intersect) inside = !inside;
    }
    return inside;
}

struct EcccSlotGuard {
    std::mutex& mu;
    std::condition_variable& cv;
    int& active;
    EcccSlotGuard(std::mutex& m, std::condition_variable& c, int& a, int maxSlots = 6)
        : mu(m), cv(c), active(a) {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&]() { return active < maxSlots; });
        active++;
    }
    ~EcccSlotGuard() {
        {
            std::lock_guard<std::mutex> lk(mu);
            active--;
        }
        cv.notify_one();
    }
};

} // namespace

WeatherService::WeatherService(AppConfig& cfg) : cfg_(cfg) {}

WeatherService::~WeatherService() {
    stop();
}

int64_t WeatherService::nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string WeatherService::formatCurrentTimeStr() {
    time_t now = std::time(nullptr);
    struct tm loc{};
    localtime_r(&now, &loc);
    int h12 = loc.tm_hour % 12;
    if (h12 == 0) h12 = 12;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d:%02d %s", h12, loc.tm_min, loc.tm_hour >= 12 ? "PM" : "AM");
    return std::string(buf);
}

bool WeatherService::loadTables(const std::string& dataDir) {
    // 1. ECCC stations
    json::Value st = json::parseFile(dataDir + "/eccc_stations.json");
    if (st.isArray()) {
        ecccStations_.clear();
        for (const auto& row : st.arr) {
            if (!row.isArray() || row.size() < 4) continue;
            EcccStation s;
            s.id = row.at(0).asString();
            s.lat = row.at(1).asNumber();
            s.lon = row.at(2).asNumber();
            s.nameFr = row.at(3).asString();
            s.hasTemp = row.size() >= 5 ? row.at(4).asInt(1) : 1;
            if (!s.id.empty()) ecccStations_.push_back(std::move(s));
        }
    }

    // 2. Icon maps
    json::Value im = json::parseFile(dataDir + "/icon_maps.json");
    if (im.isObject()) {
        auto loadMap = [](const json::Value& obj, std::unordered_map<int, IconEntry>& dst) {
            if (!obj.isObject()) return;
            for (const auto& [k, v] : obj.obj) {
                int code = std::atoi(k.c_str());
                IconEntry e;
                e.iconFile = v.get("iconFile").asString("Sun");
                e.textModifier = v.get("textModifier").asString("");
                e.mov = v.get("mov").asString("");
                e.narration = v.get("narration").asString("");
                dst[code] = std::move(e);
            }
        };
        loadMap(im.get("codeToCurrent"), codeToCurrent_);
        loadMap(im.get("codetoFcst"), codeToFcst_);
    }

    // 3. Warning settings
    json::Value ws = json::parseFile(dataDir + "/warning_settings.json");
    if (ws.isObject()) {
        if (ws.get("warningSettings").isObject()) {
            for (const auto& [k, v] : ws.get("warningSettings").obj) {
                WarningRule r;
                r.priority = v.get("priority").asNumber(44.0);
                r.severe = v.get("severe").asBool(false);
                r.color = v.get("color").asString(r.severe ? "red" : "yellow");
                r.included = v.has("included") ? v.get("included").asBool(true) : true;
                r.narration = v.get("narration").asString("");
                warningSettings_[TextRenderer::toLowerFr(k)] = std::move(r);
            }
        }
        if (ws.get("alertNameFr").isObject()) {
            for (const auto& [k, v] : ws.get("alertNameFr").obj) {
                alertNameFr_[TextRenderer::toLowerFr(k)] = v.asString();
            }
        }
        if (ws.get("alertAliases").isObject()) {
            for (const auto& [k, v] : ws.get("alertAliases").obj) {
                alertAliases_[TextRenderer::toLowerFr(k)] = v.asString();
            }
        }
        if (ws.get("quebecAlertTypes").isArray()) {
            for (const auto& v : ws.get("quebecAlertTypes").arr) {
                if (v.isString()) quebecAlertTypes_.push_back(v.str);
            }
        }
    }

    // 4. French weather phrases
    json::Value wp = json::parseFile(dataDir + "/weather_phrases_fr.json");
    if (wp.isObject() && wp.get("plain").isArray()) {
        frPhrases_.clear();
        for (const auto& p : wp.get("plain").arr) {
            std::string from = p.get("from").asString();
            std::string to = p.get("to").asString();
            if (!from.empty()) frPhrases_.emplace_back(std::move(from), std::move(to));
        }
    }

    std::fprintf(stderr, "[WeatherService] Loaded tables: %zu stations, %zu/%zu icons, %zu alerts, %zu FR phrases\n",
                 ecccStations_.size(), codeToCurrent_.size(), codeToFcst_.size(),
                 warningSettings_.size(), frPhrases_.size());
    return true;
}

int WeatherService::mapEcccIconToTwc(int ecccCode, bool isNight) const {
    switch (ecccCode) {
        case 0: return 3200;
        case 1: return 3400;
        case 2: return 3000;
        case 3: return 2800;
        case 4: return 2800;
        case 5: return 3000;
        case 6: case 12: return 1100;
        case 7: case 15: return 500;
        case 8: return 1400;
        case 9: case 19: return 400;
        case 10: return 2600;
        case 11: case 28: return 900;
        case 13: return 1200;
        case 14: return 1000;
        case 16: return 1601;
        case 17: case 18: case 25: case 40: return 1600;
        case 20: case 23: case 44: case 45: return 2100;
        case 21: case 24: return 2000;
        case 26: return 700;
        case 27: return 1800;
        case 29: return 2800;
        case 30: return 3100;
        case 31: return 3300;
        case 32: return 2900;
        case 33: case 34: return 2700;
        case 35: return 2900;
        case 36: return 1100;
        case 37: return 500;
        case 38: return 1400;
        case 39: return 400;
        case 41: case 42: case 46: case 47: return 402;
        case 43: return 2400;
        default: return isNight ? 2900 : 3000;
    }
}

std::string WeatherService::resolveIconPath(int iconCode, const std::string& type, const std::string& size) const {
    std::string set = cfg_.appearance.iconSet.empty() ? "2026" : cfg_.appearance.iconSet;
    std::string file = "Sun";
    if (type == "forecast") {
        auto it = codeToFcst_.find(iconCode);
        if (it != codeToFcst_.end()) file = it->second.iconFile;
        else {
            auto it2 = codeToCurrent_.find(iconCode);
            if (it2 != codeToCurrent_.end()) file = it2->second.iconFile;
        }
    } else {
        auto it = codeToCurrent_.find(iconCode);
        if (it != codeToCurrent_.end()) file = it->second.iconFile;
        else {
            auto it2 = codeToFcst_.find(iconCode);
            if (it2 != codeToFcst_.end()) file = it2->second.iconFile;
        }
    }
    if (type == "ldl") {
        return "images/icons/" + set + "/stills/" + file + ".mv.png";
    }
    std::string sz = (size == "medium" || size == "small") ? size : "large";
    return "images/icons/" + set + "/" + sz + "/" + file + ".webp";
}

std::string WeatherService::resolveLocalForecastMov(int iconCode) const {
    auto it = codeToFcst_.find(iconCode);
    std::string mov = (it != codeToFcst_.end() && !it->second.mov.empty()) ? it->second.mov : "partly_cloudy";
    return "images/localforecast/" + mov + ".png";
}

std::string WeatherService::resolveConditionNarration(int iconCode) const {
    auto it = codeToCurrent_.find(iconCode);
    if (it != codeToCurrent_.end() && !it->second.narration.empty()) {
        return it->second.narration;
    }
    return std::to_string(iconCode);
}

std::string WeatherService::resolveAlertNarration(const std::string& alertName) const {
    std::string lo = TextRenderer::toLowerFr(alertName);
    auto it = warningSettings_.find(lo);
    if (it != warningSettings_.end()) return it->second.narration;
    return "";
}

bool WeatherService::isAlertSevere(const std::string& alertName, const std::string& color) const {
    std::string col = toLowerAscii(color);
    if (col == "red" || col == "orange") return true;
    if (col == "yellow") return false;
    std::string lo = TextRenderer::toLowerFr(alertName);
    auto it = warningSettings_.find(lo);
    if (it != warningSettings_.end()) return it->second.severe || it->second.color == "red";
    return lo.find("tornad") != std::string::npos ||
           lo.find("avertissement") != std::string::npos ||
           lo.find("warning") != std::string::npos ||
           lo.find("alerte") != std::string::npos ||
           lo.find("amber") != std::string::npos;
}

std::string WeatherService::translateWindCardinalFr(const std::string& dir) const {
    std::string d = TextRenderer::toUpperFr(trim(dir));
    if (d.empty() || d == "CALM" || d == "CALME") return "Calme";
    if (d == "VAR" || d == "VR" || d == "VARIABLE") return "Variable";
    // Replace W -> O for French cardinal notation (W->O, NW->NO, SW->SO, WNW->ONO, etc.)
    for (char& c : d) {
        if (c == 'W') c = 'O';
    }
    return d;
}

std::string WeatherService::translateNarrativeFr(const std::string& text) const {
    if (text.empty()) return "";
    // Fast-path: if text already contains clear French weather markers, return cleaned
    std::string out = text;
    std::string lo = TextRenderer::toLowerFr(out);
    if (lo.find("ensoleill") != std::string::npos ||
        lo.find("nuageux") != std::string::npos ||
        lo.find("averses") != std::string::npos ||
        lo.find("neige") != std::string::npos ||
        lo.find("pluie") != std::string::npos ||
        lo.find("dégagé") != std::string::npos ||
        lo.find("généralement") != std::string::npos ||
        lo.find("partiellement") != std::string::npos ||
        lo.find("faible") != std::string::npos) {
        return out;
    }

    // Apply longest-first exact word-boundary case-insensitive phrase replacements (top matches)
    auto isWordChar = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (unsigned char)c >= 0x80;
    };
    for (const auto& [from, to] : frPhrases_) {
        std::string loFrom = toLowerAscii(from);
        std::string loCur = toLowerAscii(out);
        size_t pos = 0;
        while ((pos = loCur.find(loFrom, pos)) != std::string::npos) {
            bool leftOk = (pos == 0) || !isWordChar(out[pos - 1]);
            bool rightOk = (pos + from.size() >= out.size()) || !isWordChar(out[pos + from.size()]);
            if (leftOk && rightOk) {
                out.replace(pos, from.size(), to);
                loCur = toLowerAscii(out);
                pos += to.size();
            } else {
                pos += 1;
            }
        }
    }
    return out;
}

std::string WeatherService::filterBoilerplateFr(const std::string& text) {
    std::string out = text;
    static const char* kCutMarkers[] = {
        "Veuillez continuer à surveiller",
        "Continuez à surveiller",
        "Please continue to monitor",
        "Pour signaler du temps violent",
        "To report severe weather",
        "Consultez le site meteo.gc.ca",
        "Visit weather.gc.ca",
        "Pour de plus amples renseignements",
        "For more information"
    };
    for (const char* marker : kCutMarkers) {
        auto pos = out.find(marker);
        if (pos != std::string::npos) {
            auto endDot = out.find('.', pos);
            if (endDot != std::string::npos) {
                out.erase(pos, endDot - pos + 1);
            } else {
                out.erase(pos);
            }
        }
    }
    // Collapse whitespace
    std::string clean;
    clean.reserve(out.size());
    bool prevWs = false;
    for (char c : out) {
        if (c == '\r' || c == '\t') c = ' ';
        if (c == ' ') {
            if (!prevWs) clean.push_back(' ');
            prevWs = true;
        } else {
            clean.push_back(c);
            prevWs = false;
        }
    }
    return trim(clean);
}

std::string WeatherService::findNearestEcccStation(double lat, double lon) const {
    if (ecccStations_.empty()) return "qc-147"; // Montreal fallback
    double cosLat = std::cos(lat * kPi / 180.0);
    double bestScore = 1e18;
    std::string bestId = ecccStations_[0].id;
    for (const auto& s : ecccStations_) {
        double dy = s.lat - lat;
        double dx = (s.lon - lon) * cosLat;
        double dist = std::hypot(dx, dy);
        double score = dist + (s.hasTemp == 0 ? 0.25 : 0.0);
        if (score < bestScore) {
            bestScore = score;
            bestId = s.id;
        }
    }
    return bestId;
}

json::Value WeatherService::fetchEcccStationCached(const std::string& stationId, long timeoutMs, bool allowStale) {
    constexpr int64_t kFreshTtlMs = 180000;   // 3 min
    constexpr int64_t kStaleTtlMs = 1800000;  // 30 min
    constexpr int64_t kCircuitOpenMs = 90000; // 90 s

    json::Value staleDoc;
    bool hasStale = false;
    {
        std::unique_lock<std::mutex> lk(cacheMu_);
        cacheCv_.wait(lk, [&]() { return inFlightStations_.count(stationId) == 0; });

        int64_t now = nowMs();
        auto it = ecccCache_.find(stationId);
        if (it != ecccCache_.end()) {
            int64_t age = now - it->second.first;
            if (age < kFreshTtlMs) {
                return it->second.second;
            }
            if (age < kStaleTtlMs) {
                staleDoc = it->second.second;
                hasStale = true;
            }
        }
        if (timeoutMs <= 0 || now < ecccCircuitOpenUntilMs_.load()) {
            return (allowStale && hasStale) ? staleDoc : json::Value();
        }
        inFlightStations_.insert(stationId);
    }

    auto finishInFlight = [&](const json::Value& doc, bool ok) {
        bool openedCircuit = false;
        {
            std::lock_guard<std::mutex> lk(cacheMu_);
            if (ok) {
                ecccCache_[stationId] = {nowMs(), doc};
                ecccConsecutiveFails_.store(0);
            } else {
                int fails = ++ecccConsecutiveFails_;
                if (fails >= 3) {
                    int64_t now = nowMs();
                    int64_t prevUntil = ecccCircuitOpenUntilMs_.load();
                    if (now >= prevUntil) {
                        ecccCircuitOpenUntilMs_.store(now + kCircuitOpenMs);
                        openedCircuit = true;
                    }
                }
            }
            inFlightStations_.erase(stationId);
        }
        cacheCv_.notify_all();
        if (openedCircuit) {
            std::fprintf(stderr, "[WeatherService] ECCC citypage API degraded/slow; enabling Open-Meteo fallback for 90s\n");
        }
    };

    json::Value doc;
    bool ok = false;
    {
        EcccSlotGuard guard(ecccSemMu_, ecccSemCv_, ecccActiveReqs_, 6);
        if (nowMs() < ecccCircuitOpenUntilMs_.load()) {
            {
                std::lock_guard<std::mutex> lk(cacheMu_);
                inFlightStations_.erase(stationId);
            }
            cacheCv_.notify_all();
            return (allowStale && hasStale) ? staleDoc : json::Value();
        }
        std::string url = "https://api.weather.gc.ca/collections/citypageweather-realtime/items/" +
                          HttpClient::urlEncode(stationId) + "?f=json";
        long httpStatus = 0;
        doc = HttpClient::getJson(url, timeoutMs, &httpStatus);
        ok = (httpStatus >= 200 && httpStatus < 300 && doc.isObject() && doc.has("properties"));
    }

    finishInFlight(doc, ok);
    if (ok) return doc;
    return (allowStale && hasStale) ? staleDoc : json::Value();
}

void WeatherService::prefetchUniqueEcccStations() {
    std::vector<std::string> orderedUnique;
    std::unordered_set<std::string> seen;
    auto addCoord = [&](double lat, double lon) {
        std::string sid = findNearestEcccStation(lat, lon);
        if (!sid.empty() && seen.insert(sid).second) {
            orderedUnique.push_back(std::move(sid));
        }
    };

    addCoord(cfg_.mainCity.lat, cfg_.mainCity.lon);
    for (const auto& c : cfg_.eightCities) addCoord(c.lat, c.lon);
    for (const auto& c : cfg_.quebecCities) addCoord(c.lat, c.lon);
    for (const auto& c : cfg_.regionalForecasts) addCoord(c.lat, c.lon);
    for (const auto& c : cfg_.canadaCities) addCoord(c.lat, c.lon);
    for (const auto& c : cfg_.resortCities) addCoord(c.lat, c.lon);
    for (const auto& c : cfg_.mapCities.cities) addCoord(c.lat, c.lon);

    if (orderedUnique.empty()) return;
    if (nowMs() < ecccCircuitOpenUntilMs_.load()) return;

    const int64_t deadlineMs = nowMs() + 9000;
    const size_t maxWorkers = std::min<size_t>(6, orderedUnique.size());
    std::atomic<size_t> nextIdx{0};
    std::vector<std::thread> workers;
    workers.reserve(maxWorkers);
    for (size_t w = 0; w < maxWorkers; ++w) {
        workers.emplace_back([&]() {
            while (true) {
                if (nowMs() >= deadlineMs || nowMs() < ecccCircuitOpenUntilMs_.load()) break;
                size_t i = nextIdx.fetch_add(1);
                if (i >= orderedUnique.size()) break;
                fetchEcccStationCached(orderedUnique[i], 6000, false);
            }
        });
    }
    for (auto& t : workers) {
        if (t.joinable()) t.join();
    }
}

bool WeatherService::extractEcccCityObs(const json::Value& item, CityObsSummary& out, bool metric) const {
    if (!item.isObject() || !item.has("properties")) return false;
    const auto& props = item.get("properties");
    const auto& cc = props.get("currentConditions");
    if (!cc.isObject()) return false;

    double tempC = 0.0;
    if (!getBiNum(cc.get("temperature").get("value"), tempC)) return false;

    out.temp = convertTempC(tempC, metric);
    out.valid = true;
    out.condition = getBiStr(cc.get("condition"), "Nuageux");
    if (out.condition.empty()) out.condition = "Nuageux";

    double iconVal = -1;
    bool isNight = false;
    {
        time_t t = std::time(nullptr);
        struct tm loc{};
        localtime_r(&t, &loc);
        isNight = (loc.tm_hour < 6 || loc.tm_hour >= 19);
    }
    if (getBiNum(cc.get("iconCode").get("value"), iconVal)) {
        out.iconCode = mapEcccIconToTwc(static_cast<int>(iconVal), isNight);
    }

    double hum = 0, dew = 0, spd = 0, gst = 0, pres = 101.3, vis = 24.0, brg = 0;
    if (getBiNum(cc.get("relativeHumidity").get("value"), hum)) out.humidity = static_cast<int>(std::llround(hum));
    if (getBiNum(cc.get("dewpoint").get("value"), dew)) out.dewpoint = convertTempC(dew, metric);
    if (getBiNum(cc.get("wind").get("speed").get("value"), spd)) out.windSpeed = convertSpeedKmh(spd, metric);
    if (getBiNum(cc.get("wind").get("gust").get("value"), gst)) out.gusts = convertSpeedKmh(gst, metric);
    if (getBiNum(cc.get("wind").get("bearing").get("value"), brg)) out.windDeg = brg;

    std::string rawDir = getBiStr(cc.get("wind").get("direction").get("value"), "Calme");
    out.windDir = (out.windSpeed == 0) ? "Calme" : translateWindCardinalFr(rawDir);
    if (out.windDeg == 0.0 && out.windSpeed > 0) out.windDeg = cardinalToDeg(out.windDir);

    if (getBiNum(cc.get("pressure").get("value"), pres)) {
        double kpa = pres > 500.0 ? pres / 10.0 : pres;
        char buf[32];
        if (metric) std::snprintf(buf, sizeof(buf), "%.1f", kpa);
        else std::snprintf(buf, sizeof(buf), "%.2f", kpa * 0.2953);
        out.pressure = buf;
    }
    if (getBiNum(cc.get("visibility").get("value"), vis)) {
        out.visibility = std::to_string(convertSpeedKmh(vis, metric));
    }

    // Feels like (humidex / windChill)
    double hdx = 0, wc = 0;
    if (getBiNum(cc.get("humidex").get("value"), hdx) && hdx > tempC + 2.0) {
        out.feelsLike = convertTempC(hdx, metric);
        out.feelsType = "Indice humidex";
    } else if (getBiNum(cc.get("windChill").get("value"), wc) && wc < tempC - 2.0) {
        out.feelsLike = convertTempC(wc, metric);
        out.feelsType = "Refroid. éolien";
    } else {
        out.feelsLike = out.temp;
        out.feelsType = "Ressenti";
    }

    // Extract today's high/low from forecastGroup if available
    const auto& fcs = props.get("forecastGroup").get("forecasts");
    if (fcs.isArray()) {
        bool gotHi = false, gotLo = false;
        for (size_t i = 0; i < std::min<size_t>(fcs.size(), 4); ++i) {
            const auto& tArr = fcs.at(i).get("temperatures").get("temperature");
            if (!tArr.isArray() || tArr.size() == 0) continue;
            std::string cls = toLowerAscii(getBiStr(tArr.at(0).get("class")));
            double tv = 0;
            if (!getBiNum(tArr.at(0).get("value"), tv)) continue;
            if (!gotHi && (cls == "high" || cls == "maximum")) { out.high = convertTempC(tv, metric); gotHi = true; }
            if (!gotLo && (cls == "low" || cls == "minimum")) { out.low = convertTempC(tv, metric); gotLo = true; }
        }
        out.hasHighLow = gotHi || gotLo;
        if (gotHi && !gotLo) out.low = out.temp;
        if (!gotHi && gotLo) out.high = out.temp;
    }
    return true;
}

void WeatherService::fetchMainCityEcccOrTwc(WeatherSnapshot& snap,
                                            bool& gotEcccCurrent,
                                            bool& gotEcccForecast,
                                            bool& gotEcccDayparts) {
    bool metric = cfg_.appearance.isMetric();
    gotEcccCurrent = false;
    gotEcccForecast = false;
    gotEcccDayparts = false;
    std::string stId = findNearestEcccStation(cfg_.mainCity.lat, cfg_.mainCity.lon);
    json::Value item = fetchEcccStationCached(stId, 0, false);

    snap.current.cityName = cfg_.mainCity.displayName;
    if (item.isObject() && item.has("properties")) {
        const auto& props = item.get("properties");
        CityObsSummary obs;
        if (extractEcccCityObs(item, obs, metric)) {
            gotEcccCurrent = true;
            snap.current.temp = obs.temp;
            snap.current.hasTemp = true;
            snap.current.condition = obs.condition;
            snap.current.iconCode = obs.iconCode;
            snap.current.humidity = obs.humidity;
            snap.current.dewpoint = obs.dewpoint;
            snap.current.pressure = obs.pressure;
            snap.current.pressureTrend = getBiStr(props.get("currentConditions").get("pressure").get("tendency"), "");
            snap.current.visibility = obs.visibility;
            snap.current.windDir = obs.windDir;
            snap.current.windSpeed = obs.windSpeed;
            snap.current.windDeg = obs.windDeg;
            snap.current.wind = (obs.windSpeed == 0 || obs.windDir == "Calme")
                ? "Calme" : (obs.windDir + " " + std::to_string(obs.windSpeed));
            snap.current.gusts = obs.gusts;
            snap.current.feelsLike = obs.feelsLike;
            snap.current.feelsType = obs.feelsType;
        }

        // Local forecast periods (up to 6) + 7-day week ahead
        const auto& fcs = props.get("forecastGroup").get("forecasts");
        if (fcs.isArray() && fcs.size() > 0) {
            std::vector<LocalForecastPeriod> nextLocal;
            std::vector<WeekDayItem> nextWeek;
            std::map<std::string, WeekDayItem> dayOrderMap;
            std::vector<std::string> dayKeys;

            for (size_t i = 0; i < fcs.size(); ++i) {
                const auto& fc = fcs.at(i);
                std::string pFr = getBiStr(fc.get("period").get("textForecastName"), "");
                std::string pEn = fc.get("period").get("textForecastName").get("en").asString(pFr);
                std::string descFr = getBiStr(fc.get("textSummary"), "");
                std::string descEn = fc.get("textSummary").get("en").asString(descFr);
                double ic = 2;
                getBiNum(fc.get("abbreviatedForecast").get("icon").get("value"), ic);
                bool nightPeriod = (TextRenderer::toLowerFr(pFr).find("soir") != std::string::npos ||
                                    TextRenderer::toLowerFr(pFr).find("nuit") != std::string::npos ||
                                    toLowerAscii(pEn).find("night") != std::string::npos);
                int twcIcon = mapEcccIconToTwc(static_cast<int>(ic), nightPeriod);

                if (nextLocal.size() < 6 && !pFr.empty() && !descFr.empty()) {
                    LocalForecastPeriod lfp;
                    lfp.name = pFr;
                    lfp.rawName = pEn;
                    lfp.desc = descFr;
                    lfp.rawDesc = descEn;
                    lfp.iconCode = twcIcon;
                    lfp.movFile = resolveLocalForecastMov(twcIcon);
                    nextLocal.push_back(std::move(lfp));
                }

                // Group into 7-day forecast
                std::string shortDay = mapDayNameShortFr(pFr);
                if (shortDay.empty()) {
                    time_t now = std::time(nullptr);
                    struct tm loc{};
                    localtime_r(&now, &loc);
                    shortDay = frenchDayShort(loc.tm_wday);
                }
                if (dayOrderMap.find(shortDay) == dayOrderMap.end()) {
                    if (dayKeys.size() < 7) {
                        dayKeys.push_back(shortDay);
                        WeekDayItem wi;
                        wi.dayName = shortDay;
                        wi.isWeekend = (shortDay == "SAM" || shortDay == "DIM");
                        wi.iconCode = twcIcon;
                        wi.cond = getBiStr(fc.get("abbreviatedForecast").get("textSummary"), "");
                        wi.hasHigh = false;
                        dayOrderMap[shortDay] = wi;
                    }
                }
                auto dit = dayOrderMap.find(shortDay);
                if (dit != dayOrderMap.end()) {
                    const auto& tArr = fc.get("temperatures").get("temperature");
                    if (tArr.isArray() && tArr.size() > 0) {
                        std::string cls = toLowerAscii(getBiStr(tArr.at(0).get("class")));
                        double tv = 0;
                        if (getBiNum(tArr.at(0).get("value"), tv)) {
                            int tConv = convertTempC(tv, metric);
                            if (cls == "high" || cls == "maximum") {
                                dit->second.high = tConv;
                                dit->second.hasHigh = true;
                                dit->second.iconCode = twcIcon;
                                std::string abbr = getBiStr(fc.get("abbreviatedForecast").get("textSummary"), "");
                                if (!abbr.empty()) dit->second.cond = abbr;
                            } else {
                                dit->second.low = tConv;
                            }
                        }
                    }
                }
            }
            for (const auto& k : dayKeys) {
                auto& wi = dayOrderMap[k];
                if (!wi.hasHigh) wi.high = wi.low;
                nextWeek.push_back(wi);
            }
            if (!nextLocal.empty()) snap.localForecast = std::move(nextLocal);
            if (!nextWeek.empty()) {
                snap.mainWeekAhead = std::move(nextWeek);
                gotEcccForecast = true;
            }
        }

        // Hourly -> Daypart (4 slots spaced ~3 hours) + Outdoor Activity
        const auto& hrs = props.get("hourlyForecastGroup").get("hourlyForecasts");
        if (hrs.isArray() && hrs.size() > 0) {
            double lop0 = 0;
            if (getBiNum(hrs.at(0).get("lop").get("value"), lop0) && lop0 > 15.0) {
                snap.precipMode = true;
            }
            std::vector<DaypartItem> nextDayparts;
            const size_t step = hrs.size() >= 12 ? 3 : 1;
            for (size_t i = 0; i < hrs.size() && nextDayparts.size() < 4; i += step) {
                const auto& h = hrs.at(i);
                DaypartItem dp;
                std::string ts = h.get("timestamp").asString();
                std::string hhmm = extractTimeHHMM(ts);
                auto colon = hhmm.find(':');
                dp.timeLabel = (colon != std::string::npos) ? (hhmm.substr(0, colon) + "h") : hhmm;
                double tC = 0, ic = 2, wspd = 0;
                getBiNum(h.get("temperature").get("value"), tC);
                getBiNum(h.get("iconCode").get("value"), ic);
                getBiNum(h.get("wind").get("speed").get("value"), wspd);
                dp.temp = convertTempC(tC, metric);
                dp.cond = getBiStr(h.get("condition"), "Nuageux");
                int hrNum = std::atoi(dp.timeLabel.c_str());
                dp.iconCode = mapEcccIconToTwc(static_cast<int>(ic), hrNum < 6 || hrNum >= 19);
                std::string wdir = translateWindCardinalFr(getBiStr(h.get("wind").get("direction").get("value"), "Calme"));
                int sp = convertSpeedKmh(wspd, metric);
                dp.wind = (sp == 0 || wdir == "Calme") ? "Calme" : (wdir + " " + std::to_string(sp) + (metric ? " km/h" : " mph"));
                nextDayparts.push_back(std::move(dp));
            }
            if (!nextDayparts.empty()) {
                snap.dayparts = std::move(nextDayparts);
                gotEcccDayparts = true;
            }

            // Outdoor activity uses current/next slot
            const auto& h0 = hrs.at(0);
            double tC = 0, ic = 2, wspd = 0, hdx = 0, wc = 0;
            getBiNum(h0.get("temperature").get("value"), tC);
            getBiNum(h0.get("iconCode").get("value"), ic);
            getBiNum(h0.get("wind").get("speed").get("value"), wspd);
            snap.outdoor.temp = convertTempC(tC, metric);
            snap.outdoor.cond = getBiStr(h0.get("condition"), snap.current.condition);
            time_t now = std::time(nullptr);
            struct tm loc{};
            localtime_r(&now, &loc);
            snap.outdoor.isNight = (loc.tm_hour < 6 || loc.tm_hour >= 19);
            snap.outdoor.timeLabel = (loc.tm_hour < 12) ? "Cet avant-midi"
                                   : (loc.tm_hour < 18) ? "Cet après-midi" : "Ce soir";
            snap.outdoor.iconCode = mapEcccIconToTwc(static_cast<int>(ic), snap.outdoor.isNight);
            std::string wdir = translateWindCardinalFr(getBiStr(h0.get("wind").get("direction").get("value"), "Calme"));
            int sp = convertSpeedKmh(wspd, metric);
            snap.outdoor.wind = (sp == 0 || wdir == "Calme") ? "Calme" : (wdir + " " + std::to_string(sp) + (metric ? " km/h" : " mph"));
            if (getBiNum(h0.get("humidex").get("value"), hdx) && hdx > tC + 3.0) {
                snap.outdoor.feelsLike = convertTempC(hdx, metric);
                snap.outdoor.feelsType = "Indice humidex";
            } else if (getBiNum(h0.get("windChill").get("value"), wc) && wc < tC - 3.0) {
                snap.outdoor.feelsLike = convertTempC(wc, metric);
                snap.outdoor.feelsType = "Refroid. éolien";
            } else {
                snap.outdoor.feelsLike = snap.outdoor.temp;
                snap.outdoor.feelsType = "Ressenti";
            }
        }

        // Rise/set + regional normals for Almanac
        snap.almanac.stationName = cfg_.mainCity.displayName;
        const auto& rs = props.get("riseSet");
        if (rs.isObject()) {
            std::string sr = getBiStr(rs.get("sunrise"));
            std::string ss = getBiStr(rs.get("sunset"));
            if (!sr.empty()) { snap.almanac.sunrise1 = extractTimeHHMM(sr); snap.almanac.sunrise2 = snap.almanac.sunrise1; }
            if (!ss.empty()) { snap.almanac.sunset1 = extractTimeHHMM(ss); snap.almanac.sunset2 = snap.almanac.sunset1; }
        }
        const auto& norms = props.get("forecastGroup").get("regionalNormals").get("temperature");
        if (norms.isArray()) {
            for (const auto& nt : norms.arr) {
                std::string cls = toLowerAscii(getBiStr(nt.get("class")));
                double v = 0;
                if (getBiNum(nt.get("value"), v)) {
                    if (cls == "high" || cls == "maximum") snap.almanac.avgHigh = std::to_string(convertTempC(v, metric)) + "°";
                    else if (cls == "low" || cls == "minimum") snap.almanac.avgLow = std::to_string(convertTempC(v, metric)) + "°";
                }
            }
        }
    }
}

void WeatherService::fetchMainCityFromOpenMeteo(WeatherSnapshot& snap,
                                                bool needCurrent,
                                                bool needForecasts,
                                                bool needDayparts,
                                                bool needAlmanacYesterday) {
    if (!needCurrent && !needForecasts && !needDayparts && !needAlmanacYesterday) return;
    bool metric = cfg_.appearance.isMetric();
    char url[1024];
    std::snprintf(url, sizeof(url),
        "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
        "&current=temperature_2m,relative_humidity_2m,dew_point_2m,apparent_temperature,is_day,precipitation,weather_code,pressure_msl,wind_speed_10m,wind_direction_10m,wind_gusts_10m"
        "&hourly=temperature_2m,apparent_temperature,precipitation_probability,weather_code,visibility,wind_speed_10m,wind_direction_10m,is_day"
        "&daily=weather_code,temperature_2m_max,temperature_2m_min,sunrise,sunset,precipitation_sum"
        "&past_days=1&forecast_days=7&timezone=auto",
        cfg_.mainCity.lat, cfg_.mainCity.lon);
    long status = 0;
    json::Value om = HttpClient::getJson(url, 8000, &status);
    if (status < 200 || status >= 300 || !om.isObject()) return;

    const auto& cur = om.get("current");
    const auto& hourly = om.get("hourly");
    const auto& daily = om.get("daily");

    // Determine current local hour index in hourly.time ("YYYY-MM-DDTHH:MM")
    size_t curHourIdx = 0;
    const auto& hTimes = hourly.get("time");
    if (hTimes.isArray() && hTimes.size() > 0) {
        std::string curTimeStr = cur.get("time").asString();
        std::string curPrefix = curTimeStr.size() >= 13 ? curTimeStr.substr(0, 13) : "";
        if (curPrefix.empty()) {
            time_t now = std::time(nullptr);
            struct tm loc{};
            localtime_r(&now, &loc);
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d",
                          loc.tm_year + 1900, loc.tm_mon + 1, loc.tm_mday, loc.tm_hour);
            curPrefix = buf;
        }
        for (size_t i = 0; i < hTimes.size(); ++i) {
            std::string ht = hTimes.at(i).asString();
            if (ht.size() >= 13 && ht.substr(0, 13) >= curPrefix) {
                curHourIdx = i;
                break;
            }
        }
    }

    if (needCurrent && cur.isObject() && cur.has("temperature_2m") && !cur.get("temperature_2m").isNull()) {
        double tempC = cur.get("temperature_2m").asNumber(0.0);
        double appC = cur.get("apparent_temperature").asNumber(tempC);
        double dewC = cur.get("dew_point_2m").asNumber(tempC);
        double hum = cur.get("relative_humidity_2m").asNumber(0.0);
        double pMsl = cur.get("pressure_msl").asNumber(1013.2);
        double wSpd = cur.get("wind_speed_10m").asNumber(0.0);
        double wDir = cur.get("wind_direction_10m").asNumber(0.0);
        double wGst = cur.get("wind_gusts_10m").asNumber(0.0);
        int wmo = cur.get("weather_code").asInt(3);
        bool isNight = (cur.get("is_day").asInt(1) == 0);
        double precip = cur.get("precipitation").asNumber(0.0);
        if (precip > 0.0) snap.precipMode = true;

        snap.current.cityName = cfg_.mainCity.displayName;
        snap.current.temp = convertTempC(tempC, metric);
        snap.current.hasTemp = true;
        snap.current.condition = wmoCodeToConditionFr(wmo, isNight);
        snap.current.iconCode = wmoCodeToTwcIcon(wmo, isNight);
        snap.current.humidity = static_cast<int>(std::llround(hum));
        snap.current.dewpoint = convertTempC(dewC, metric);
        snap.current.windSpeed = convertSpeedKmh(wSpd, metric);
        snap.current.windDeg = wDir;
        snap.current.windDir = (snap.current.windSpeed == 0) ? "Calme" : degToFrenchCardinal(wDir);
        snap.current.wind = (snap.current.windSpeed == 0 || snap.current.windDir == "Calme")
            ? "Calme" : (snap.current.windDir + " " + std::to_string(snap.current.windSpeed));
        snap.current.gusts = convertSpeedKmh(wGst, metric);

        snap.current.feelsLike = convertTempC(appC, metric);
        if (appC > tempC + 2.0) snap.current.feelsType = "Indice humidex";
        else if (appC < tempC - 2.0) snap.current.feelsType = "Refroid. éolien";
        else snap.current.feelsType = "Ressenti";

        double kpa = pMsl / 10.0;
        char pbuf[32];
        if (metric) std::snprintf(pbuf, sizeof(pbuf), "%.1f", kpa);
        else std::snprintf(pbuf, sizeof(pbuf), "%.2f", kpa * 0.2953);
        snap.current.pressure = pbuf;

        const auto& visArr = hourly.get("visibility");
        if (visArr.isArray() && curHourIdx < visArr.size() && visArr.at(curHourIdx).isNumber()) {
            double visKm = visArr.at(curHourIdx).asNumber(24000.0) / 1000.0;
            snap.current.visibility = std::to_string(std::max(1, convertSpeedKmh(visKm, metric)));
        }
    }

    if (needDayparts && hTimes.isArray() && hTimes.size() > curHourIdx) {
        const auto& hTemps = hourly.get("temperature_2m");
        const auto& hApps = hourly.get("apparent_temperature");
        const auto& hCodes = hourly.get("weather_code");
        const auto& hWSpd = hourly.get("wind_speed_10m");
        const auto& hWDir = hourly.get("wind_direction_10m");
        const auto& hIsDay = hourly.get("is_day");
        const auto& hPop = hourly.get("precipitation_probability");

        if (hPop.isArray() && curHourIdx < hPop.size() && hPop.at(curHourIdx).asNumber(0.0) > 15.0) {
            snap.precipMode = true;
        }

        std::vector<DaypartItem> dps;
        for (size_t k = 0; k < 4; ++k) {
            size_t idx = curHourIdx + k * 3;
            if (idx >= hTimes.size()) break;
            DaypartItem dp;
            std::string ts = hTimes.at(idx).asString();
            auto tPos = ts.find('T');
            int hrNum = (tPos != std::string::npos && tPos + 2 < ts.size()) ? std::atoi(ts.substr(tPos + 1, 2).c_str()) : 12;
            dp.timeLabel = std::to_string(hrNum) + "h";
            double tC = hTemps.at(idx).asNumber(0.0);
            int wmo = hCodes.at(idx).asInt(3);
            bool isNight = hIsDay.isArray() && idx < hIsDay.size() ? (hIsDay.at(idx).asInt(1) == 0) : (hrNum < 6 || hrNum >= 19);
            dp.temp = convertTempC(tC, metric);
            dp.cond = wmoCodeToConditionFr(wmo, isNight);
            dp.iconCode = wmoCodeToTwcIcon(wmo, isNight);
            int sp = convertSpeedKmh(hWSpd.at(idx).asNumber(0.0), metric);
            std::string wd = (sp == 0) ? "Calme" : degToFrenchCardinal(hWDir.at(idx).asNumber(0.0));
            dp.wind = (sp == 0) ? "Calme" : (wd + " " + std::to_string(sp) + (metric ? " km/h" : " mph"));
            dps.push_back(std::move(dp));
        }
        if (!dps.empty()) snap.dayparts = std::move(dps);

        // Outdoor activity from current hour slot
        double tC = hTemps.at(curHourIdx).asNumber(snap.current.temp);
        double appC = hApps.isArray() && curHourIdx < hApps.size() ? hApps.at(curHourIdx).asNumber(tC) : tC;
        int wmo = hCodes.at(curHourIdx).asInt(3);
        bool isNight = hIsDay.isArray() && curHourIdx < hIsDay.size() ? (hIsDay.at(curHourIdx).asInt(1) == 0) : false;
        time_t now = std::time(nullptr);
        struct tm loc{};
        localtime_r(&now, &loc);
        snap.outdoor.temp = convertTempC(tC, metric);
        snap.outdoor.cond = wmoCodeToConditionFr(wmo, isNight);
        snap.outdoor.isNight = isNight;
        snap.outdoor.timeLabel = (loc.tm_hour < 12) ? "Cet avant-midi"
                               : (loc.tm_hour < 18) ? "Cet après-midi" : "Ce soir";
        snap.outdoor.iconCode = wmoCodeToTwcIcon(wmo, isNight);
        int sp = convertSpeedKmh(hWSpd.at(curHourIdx).asNumber(0.0), metric);
        std::string wd = (sp == 0) ? "Calme" : degToFrenchCardinal(hWDir.at(curHourIdx).asNumber(0.0));
        snap.outdoor.wind = (sp == 0) ? "Calme" : (wd + " " + std::to_string(sp) + (metric ? " km/h" : " mph"));
        snap.outdoor.feelsLike = convertTempC(appC, metric);
        if (appC > tC + 3.0) snap.outdoor.feelsType = "Indice humidex";
        else if (appC < tC - 3.0) snap.outdoor.feelsType = "Refroid. éolien";
        else snap.outdoor.feelsType = "Ressenti";
    }

    const auto& dTimes = daily.get("time");
    const auto& dMax = daily.get("temperature_2m_max");
    const auto& dMin = daily.get("temperature_2m_min");
    const auto& dCode = daily.get("weather_code");
    const auto& dSr = daily.get("sunrise");
    const auto& dSs = daily.get("sunset");
    const auto& dPrecip = daily.get("precipitation_sum");

    if (dTimes.isArray() && dTimes.size() >= 2) {
        // Almanac yesterday (index 0 because past_days=1) + sunrise/sunset (index 1 & 2)
        if (needAlmanacYesterday) {
            if (dMax.at(0).isNumber()) snap.almanac.yesterdayHigh = std::to_string(convertTempC(dMax.at(0).asNumber(), metric)) + "°";
            if (dMin.at(0).isNumber()) snap.almanac.yesterdayLow = std::to_string(convertTempC(dMin.at(0).asNumber(), metric)) + "°";
        }
        if (snap.almanac.stationName.empty()) snap.almanac.stationName = cfg_.mainCity.displayName;
        if (dSr.isArray() && dSr.size() > 1 && dSr.at(1).isString()) snap.almanac.sunrise1 = extractTimeHHMM(dSr.at(1).asString());
        if (dSs.isArray() && dSs.size() > 1 && dSs.at(1).isString()) snap.almanac.sunset1 = extractTimeHHMM(dSs.at(1).asString());
        if (dSr.isArray() && dSr.size() > 2 && dSr.at(2).isString()) snap.almanac.sunrise2 = extractTimeHHMM(dSr.at(2).asString());
        else snap.almanac.sunrise2 = snap.almanac.sunrise1;
        if (dSs.isArray() && dSs.size() > 2 && dSs.at(2).isString()) snap.almanac.sunset2 = extractTimeHHMM(dSs.at(2).asString());
        else snap.almanac.sunset2 = snap.almanac.sunset1;

        if (needForecasts) {
            std::vector<WeekDayItem> week;
            for (size_t i = 1; i < dTimes.size() && week.size() < 7; ++i) {
                int wday = isoDateToWeekday(dTimes.at(i).asString());
                int wmo = dCode.at(i).asInt(3);
                WeekDayItem wi;
                wi.dayName = frenchDayShort(wday);
                wi.isWeekend = (wday == 0 || wday == 6);
                wi.iconCode = wmoCodeToTwcIcon(wmo, false);
                wi.cond = wmoCodeToConditionFr(wmo, false);
                wi.high = convertTempC(dMax.at(i).asNumber(0.0), metric);
                wi.low = convertTempC(dMin.at(i).asNumber(0.0), metric);
                wi.hasHigh = true;
                week.push_back(std::move(wi));
            }
            if (!week.empty()) snap.mainWeekAhead = std::move(week);

            // Synthesize local forecast periods ONLY if ECCC didn't provide any and snapshot has none
            if (snap.localForecast.empty()) {
                for (size_t i = 1; i < dTimes.size() && snap.localForecast.size() < 6; ++i) {
                    int wday = isoDateToWeekday(dTimes.at(i).asString());
                    int wmo = dCode.at(i).asInt(3);
                    int hi = convertTempC(dMax.at(i).asNumber(0.0), metric);
                    int lo = convertTempC(dMin.at(i).asNumber(0.0), metric);
                    std::string cond = wmoCodeToConditionFr(wmo, false);
                    std::string pName = (i == 1) ? "Aujourd'hui" : (i == 2) ? "Demain" : frenchDayFull(wday);
                    double pr = dPrecip.isArray() && i < dPrecip.size() ? dPrecip.at(i).asNumber(0.0) : 0.0;
                    std::string desc = cond + ". Maximum " + std::to_string(hi) + "°. Minimum " + std::to_string(lo) + "°.";
                    if (pr >= 1.0) {
                        char pbuf[64];
                        std::snprintf(pbuf, sizeof(pbuf), " Précipitations prévues : %.0f mm.", pr);
                        desc += pbuf;
                    }
                    LocalForecastPeriod lfp;
                    lfp.name = pName;
                    lfp.rawName = pName;
                    lfp.desc = desc;
                    lfp.rawDesc = desc;
                    lfp.iconCode = wmoCodeToTwcIcon(wmo, false);
                    lfp.movFile = resolveLocalForecastMov(lfp.iconCode);
                    snap.localForecast.push_back(std::move(lfp));
                }
            }
        }
    }
}

void WeatherService::fetchOpenMeteoBatch(const std::vector<CityCoord>& missing,
                                         std::unordered_map<std::string, OpenMeteoCityData>& outMap,
                                         bool needWeekAhead) {
    if (missing.empty()) return;
    bool metric = cfg_.appearance.isMetric();
    const size_t chunkSize = 30;
    const int fcDays = needWeekAhead ? 7 : 3;

    for (size_t start = 0; start < missing.size(); start += chunkSize) {
        size_t end = std::min(missing.size(), start + chunkSize);
        std::ostringstream lats, lons;
        for (size_t i = start; i < end; ++i) {
            if (i > start) { lats << ','; lons << ','; }
            char lb[32], ob[32];
            std::snprintf(lb, sizeof(lb), "%.3f", missing[i].lat);
            std::snprintf(ob, sizeof(ob), "%.3f", missing[i].lon);
            lats << lb;
            lons << ob;
        }
        std::string url = "https://api.open-meteo.com/v1/forecast?latitude=" + lats.str() +
                          "&longitude=" + lons.str() +
                          "&current=temperature_2m,relative_humidity_2m,dew_point_2m,apparent_temperature,is_day,weather_code,pressure_msl,wind_speed_10m,wind_direction_10m,wind_gusts_10m"
                          "&hourly=visibility"
                          "&daily=weather_code,temperature_2m_max,temperature_2m_min"
                          "&forecast_days=" + std::to_string(fcDays) + "&timezone=auto";
        long status = 0;
        json::Value doc = HttpClient::getJson(url, 8000, &status);
        if (status < 200 || status >= 300) continue;

        auto parseItem = [&](size_t localIdx, const json::Value& item) {
            size_t gIdx = start + localIdx;
            if (gIdx >= missing.size() || !item.isObject()) return;
            const auto& cur = item.get("current");
            if (!cur.isObject() || !cur.has("temperature_2m") || cur.get("temperature_2m").isNull()) return;

            OpenMeteoCityData data;
            CityObsSummary& obs = data.obs;
            obs.displayName = missing[gIdx].displayName;
            obs.extraName = missing[gIdx].extraName;
            obs.lat = missing[gIdx].lat;
            obs.lon = missing[gIdx].lon;

            double tempC = cur.get("temperature_2m").asNumber(0.0);
            double appC = cur.get("apparent_temperature").asNumber(tempC);
            double dewC = cur.get("dew_point_2m").asNumber(tempC);
            double hum = cur.get("relative_humidity_2m").asNumber(0.0);
            double pMsl = cur.get("pressure_msl").asNumber(1013.2);
            double wSpd = cur.get("wind_speed_10m").asNumber(0.0);
            double wDir = cur.get("wind_direction_10m").asNumber(0.0);
            double wGst = cur.get("wind_gusts_10m").asNumber(0.0);
            int wmo = cur.get("weather_code").asInt(3);
            bool isNight = (cur.get("is_day").asInt(1) == 0);

            obs.temp = convertTempC(tempC, metric);
            obs.valid = true;
            obs.condition = wmoCodeToConditionFr(wmo, isNight);
            obs.iconCode = wmoCodeToTwcIcon(wmo, isNight);
            obs.humidity = static_cast<int>(std::llround(hum));
            obs.dewpoint = convertTempC(dewC, metric);
            obs.windSpeed = convertSpeedKmh(wSpd, metric);
            obs.windDeg = wDir;
            obs.windDir = (obs.windSpeed == 0) ? "Calme" : degToFrenchCardinal(wDir);
            obs.gusts = convertSpeedKmh(wGst, metric);
            obs.feelsLike = convertTempC(appC, metric);
            if (appC > tempC + 2.0) obs.feelsType = "Indice humidex";
            else if (appC < tempC - 2.0) obs.feelsType = "Refroid. éolien";
            else obs.feelsType = "Ressenti";

            double kpa = pMsl / 10.0;
            char pbuf[32];
            if (metric) std::snprintf(pbuf, sizeof(pbuf), "%.1f", kpa);
            else std::snprintf(pbuf, sizeof(pbuf), "%.2f", kpa * 0.2953);
            obs.pressure = pbuf;

            // Find current hour visibility
            const auto& hourly = item.get("hourly");
            const auto& visArr = hourly.get("visibility");
            const auto& hTimes = hourly.get("time");
            if (visArr.isArray() && visArr.size() > 0) {
                size_t vIdx = 0;
                std::string curT = cur.get("time").asString();
                if (hTimes.isArray() && curT.size() >= 13) {
                    std::string pfx = curT.substr(0, 13);
                    for (size_t k = 0; k < hTimes.size(); ++k) {
                        std::string ht = hTimes.at(k).asString();
                        if (ht.size() >= 13 && ht.substr(0, 13) >= pfx) { vIdx = k; break; }
                    }
                }
                if (vIdx < visArr.size() && visArr.at(vIdx).isNumber()) {
                    double visKm = visArr.at(vIdx).asNumber(24000.0) / 1000.0;
                    obs.visibility = std::to_string(std::max(1, convertSpeedKmh(visKm, metric)));
                }
            }

            const auto& daily = item.get("daily");
            const auto& dTimes = daily.get("time");
            const auto& dMax = daily.get("temperature_2m_max");
            const auto& dMin = daily.get("temperature_2m_min");
            const auto& dCode = daily.get("weather_code");
            if (dTimes.isArray() && dTimes.size() > 0) {
                if (dMax.at(0).isNumber() && dMin.at(0).isNumber()) {
                    obs.high = convertTempC(dMax.at(0).asNumber(), metric);
                    obs.low = convertTempC(dMin.at(0).asNumber(), metric);
                    obs.hasHighLow = true;
                }
                for (size_t d = 0; d < dTimes.size() && d < 3; ++d) {
                    data.mapForecastTemp.push_back(convertTempC(dMax.at(d).asNumber(tempC), metric));
                    data.mapForecastIcon.push_back(wmoCodeToTwcIcon(dCode.at(d).asInt(wmo), false));
                }
                if (needWeekAhead) {
                    for (size_t d = 0; d < dTimes.size() && data.weekAhead.size() < 7; ++d) {
                        int wday = isoDateToWeekday(dTimes.at(d).asString());
                        int dwmo = dCode.at(d).asInt(wmo);
                        WeekDayItem wi;
                        wi.dayName = frenchDayShort(wday);
                        wi.isWeekend = (wday == 0 || wday == 6);
                        wi.iconCode = wmoCodeToTwcIcon(dwmo, false);
                        wi.cond = wmoCodeToConditionFr(dwmo, false);
                        wi.high = convertTempC(dMax.at(d).asNumber(tempC), metric);
                        wi.low = convertTempC(dMin.at(d).asNumber(tempC), metric);
                        wi.hasHigh = true;
                        data.weekAhead.push_back(std::move(wi));
                    }
                    data.hasWeek = !data.weekAhead.empty();
                }
            }
            data.hasObs = true;
            outMap[coordKey(missing[gIdx].lat, missing[gIdx].lon)] = std::move(data);
        };

        if (doc.isArray()) {
            for (size_t i = 0; i < doc.size(); ++i) parseItem(i, doc.at(i));
        } else if (doc.isObject()) {
            parseItem(0, doc);
        }
    }
}

void WeatherService::fetchCityList(const std::vector<CityCoord>& list, std::vector<CityObsSummary>& out, bool withHighLow) {
    bool metric = cfg_.appearance.isMetric();
    std::vector<CityObsSummary> next;
    next.resize(list.size());
    for (size_t i = 0; i < list.size(); ++i) {
        CityObsSummary s;
        s.displayName = list[i].displayName;
        s.extraName = list[i].extraName;
        s.lat = list[i].lat;
        s.lon = list[i].lon;
        std::string stId = findNearestEcccStation(list[i].lat, list[i].lon);
        json::Value doc = fetchEcccStationCached(stId, 0, false);
        extractEcccCityObs(doc, s, metric);
        next[i] = std::move(s);
    }
    out = std::move(next);
}

void WeatherService::fetchQuebecWeekAhead(WeatherSnapshot& snap) {
    bool metric = cfg_.appearance.isMetric();
    std::vector<CityWeekAhead> next;
    std::vector<CityCoord> targets;
    targets.push_back(cfg_.mainCity);
    for (const auto& c : cfg_.eightCities) {
        if (targets.size() >= 8) break;
        if (c.displayName != cfg_.mainCity.displayName) targets.push_back(c);
    }

    for (const auto& city : targets) {
        CityWeekAhead cwa;
        cwa.cityName = city.displayName;
        std::string stId = findNearestEcccStation(city.lat, city.lon);
        json::Value doc = fetchEcccStationCached(stId, 0, false);
        const auto& fcs = doc.get("properties").get("forecastGroup").get("forecasts");
        if (fcs.isArray()) {
            std::map<std::string, WeekDayItem> dmap;
            std::vector<std::string> keys;
            for (size_t i = 0; i < fcs.size(); ++i) {
                const auto& fc = fcs.at(i);
                std::string pFr = getBiStr(fc.get("period").get("textForecastName"), "");
                std::string sd = mapDayNameShortFr(pFr);
                if (sd.empty()) {
                    time_t now = std::time(nullptr);
                    struct tm loc{};
                    localtime_r(&now, &loc);
                    sd = frenchDayShort(loc.tm_wday);
                }
                double ic = 2;
                getBiNum(fc.get("abbreviatedForecast").get("icon").get("value"), ic);
                bool night = TextRenderer::toLowerFr(pFr).find("soir") != std::string::npos ||
                             TextRenderer::toLowerFr(pFr).find("nuit") != std::string::npos;
                int twcIcon = mapEcccIconToTwc(static_cast<int>(ic), night);
                if (dmap.find(sd) == dmap.end()) {
                    if (keys.size() >= 7) continue;
                    keys.push_back(sd);
                    WeekDayItem wi;
                    wi.dayName = sd;
                    wi.isWeekend = (sd == "SAM" || sd == "DIM");
                    wi.iconCode = twcIcon;
                    wi.cond = getBiStr(fc.get("abbreviatedForecast").get("textSummary"), "");
                    wi.hasHigh = false;
                    dmap[sd] = wi;
                }
                auto& wi = dmap[sd];
                const auto& tArr = fc.get("temperatures").get("temperature");
                if (tArr.isArray() && tArr.size() > 0) {
                    std::string cls = toLowerAscii(getBiStr(tArr.at(0).get("class")));
                    double tv = 0;
                    if (getBiNum(tArr.at(0).get("value"), tv)) {
                        int tc = convertTempC(tv, metric);
                        if (cls == "high" || cls == "maximum") {
                            wi.high = tc;
                            wi.hasHigh = true;
                            wi.iconCode = twcIcon;
                            std::string ab = getBiStr(fc.get("abbreviatedForecast").get("textSummary"), "");
                            if (!ab.empty()) wi.cond = ab;
                        } else {
                            wi.low = tc;
                        }
                    }
                }
            }
            for (const auto& k : keys) {
                auto& wi = dmap[k];
                if (!wi.hasHigh) wi.high = wi.low;
                cwa.days.push_back(wi);
            }
        }
        next.push_back(std::move(cwa));
    }
    snap.quebecWeekAhead = std::move(next);
}

void WeatherService::fetchMapCities(WeatherSnapshot& snap) {
    bool metric = cfg_.appearance.isMetric();
    std::vector<MapCityWeather> next;
    time_t now = std::time(nullptr);
    struct tm loc1{}, loc2{};
    localtime_r(&now, &loc1);
    time_t tom = now + 86400;
    localtime_r(&tom, &loc2);
    snap.mapForecastDayNames = {"Aujourd'hui", "Demain", frenchDayFull((loc2.tm_wday + 1) % 7)};

    for (const auto& mc : cfg_.mapCities.cities) {
        MapCityWeather mw;
        mw.name = mc.name;
        mw.lat = mc.lat;
        mw.lon = mc.lon;
        mw.left = mc.left;
        mw.top = mc.top;
        std::string stId = findNearestEcccStation(mc.lat, mc.lon);
        json::Value doc = fetchEcccStationCached(stId, 0, false);
        CityObsSummary obs;
        if (extractEcccCityObs(doc, obs, metric)) {
            mw.valid = true;
            mw.currentTemp = obs.temp;
            mw.currentIcon = obs.iconCode;
            // Extract next 2 daytime forecasts
            const auto& fcs = doc.get("properties").get("forecastGroup").get("forecasts");
            if (fcs.isArray()) {
                for (size_t i = 0; i < fcs.size() && mw.forecastTemp.size() < 3; ++i) {
                    const auto& fc = fcs.at(i);
                    const auto& tArr = fc.get("temperatures").get("temperature");
                    if (!tArr.isArray() || tArr.size() == 0) continue;
                    std::string cls = toLowerAscii(getBiStr(tArr.at(0).get("class")));
                    if (cls != "high" && cls != "maximum" && !mw.forecastTemp.empty()) continue;
                    double tv = 0, ic = 2;
                    getBiNum(tArr.at(0).get("value"), tv);
                    getBiNum(fc.get("abbreviatedForecast").get("icon").get("value"), ic);
                    mw.forecastTemp.push_back(convertTempC(tv, metric));
                    mw.forecastIcon.push_back(mapEcccIconToTwc(static_cast<int>(ic), false));
                }
            }
            while (mw.forecastTemp.size() < 2) {
                mw.forecastTemp.push_back(mw.currentTemp);
                mw.forecastIcon.push_back(mw.currentIcon);
            }
        }
        next.push_back(std::move(mw));
    }
    snap.mapCities = std::move(next);
}

void WeatherService::fetchAlmanacAndPrecip(WeatherSnapshot& snap) {
    bool metric = cfg_.appearance.isMetric();
    time_t now = std::time(nullptr);
    struct tm loc{};
    localtime_r(&now, &loc);
    int year = loc.tm_year + 1900;
    int mon = loc.tm_mon + 1;
    int day = loc.tm_mday;
    snap.almanac.dateLabel = std::to_string(day) + " " + TextRenderer::toUpperFr(frenchMonthFull(loc.tm_mon));
    snap.almanac.day1Name = frenchDayFull(loc.tm_wday);
    snap.almanac.day2Name = frenchDayFull((loc.tm_wday + 1) % 7);

    if (nowMs() < ecccCircuitOpenUntilMs_.load()) return;

    // 1. Yesterday's high/low + Monthly precip from climate-daily
    char url[512];
    std::snprintf(url, sizeof(url),
        "https://api.weather.gc.ca/collections/climate-daily/items?f=json&bbox=%.3f,%.3f,%.3f,%.3f&LOCAL_YEAR=%d&LOCAL_MONTH=%d&sortby=-LOCAL_DAY&limit=40",
        cfg_.mainCity.lon - 0.35, cfg_.mainCity.lat - 0.25,
        cfg_.mainCity.lon + 0.35, cfg_.mainCity.lat + 0.25, year, mon);
    json::Value cd = HttpClient::getJson(url, 5000);
    if (cd.isObject() && cd.get("features").isArray()) {
        std::map<std::string, double> precipByStation;
        std::map<std::string, int> countByStation;
        bool gotYesterday = false;
        for (const auto& f : cd.get("features").arr) {
            const auto& p = f.get("properties");
            if (!gotYesterday && p.has("MAX_TEMPERATURE") && !p.get("MAX_TEMPERATURE").isNull() &&
                p.has("MIN_TEMPERATURE") && !p.get("MIN_TEMPERATURE").isNull()) {
                snap.almanac.yesterdayHigh = std::to_string(convertTempC(p.get("MAX_TEMPERATURE").asNumber(), metric)) + "°";
                snap.almanac.yesterdayLow = std::to_string(convertTempC(p.get("MIN_TEMPERATURE").asNumber(), metric)) + "°";
                gotYesterday = true;
            }
            std::string cid = p.get("CLIMATE_IDENTIFIER").asString();
            if (!cid.empty() && p.has("TOTAL_PRECIPITATION") && !p.get("TOTAL_PRECIPITATION").isNull()) {
                precipByStation[cid] += p.get("TOTAL_PRECIPITATION").asNumber();
                countByStation[cid] += 1;
            }
        }
        std::string bestSt;
        int bestCnt = 0;
        for (const auto& [cid, cnt] : countByStation) {
            if (cnt > bestCnt) { bestCnt = cnt; bestSt = cid; }
        }
        if (!bestSt.empty()) {
            double mm = precipByStation[bestSt];
            char buf[32];
            if (metric) std::snprintf(buf, sizeof(buf), "%.1f", mm);
            else std::snprintf(buf, sizeof(buf), "%.2f", mm / 25.4);
            snap.current.monthlyPrecip = buf;
        }
    }

    // 2. Daily records from ltce-temperature
    std::snprintf(url, sizeof(url),
        "https://api.weather.gc.ca/collections/ltce-temperature/items?f=json&bbox=%.3f,%.3f,%.3f,%.3f&LOCAL_MONTH=%d&LOCAL_DAY=%d&limit=1",
        cfg_.mainCity.lon - 0.6, cfg_.mainCity.lat - 0.5,
        cfg_.mainCity.lon + 0.6, cfg_.mainCity.lat + 0.5, mon, day);
    json::Value ltce = HttpClient::getJson(url, 5000);
    if (ltce.isObject() && ltce.get("features").isArray() && ltce.get("features").size() > 0) {
        const auto& p = ltce.get("features").at(0).get("properties");
        if (p.has("RECORD_HIGH_MAX_TEMP") && !p.get("RECORD_HIGH_MAX_TEMP").isNull()) {
            snap.almanac.recordHigh = std::to_string(convertTempC(p.get("RECORD_HIGH_MAX_TEMP").asNumber(), metric)) + "°";
            snap.almanac.recordHighYear = p.get("RECORD_HIGH_MAX_TEMP_YR").asString("N/A");
        }
        if (p.has("RECORD_LOW_MIN_TEMP") && !p.get("RECORD_LOW_MIN_TEMP").isNull()) {
            snap.almanac.recordLow = std::to_string(convertTempC(p.get("RECORD_LOW_MIN_TEMP").asNumber(), metric)) + "°";
            snap.almanac.recordLowYear = p.get("RECORD_LOW_MIN_TEMP_YR").asString("N/A");
        }
    }
}

void WeatherService::fetchAirQuality(WeatherSnapshot& snap) {
    snap.airQuality.cityName = cfg_.mainCity.displayName;
    time_t now = std::time(nullptr);
    struct tm loc{};
    localtime_r(&now, &loc);
    snap.airQuality.dayLabel = frenchDayFull(loc.tm_wday) + " :";

    bool gotEcccAq = false;
    double aqhi = 2.0;
    std::vector<std::string> pollutants;

    if (nowMs() >= ecccCircuitOpenUntilMs_.load()) {
        char url[512];
        std::snprintf(url, sizeof(url),
            "https://api.weather.gc.ca/collections/aqhi-observations-realtime/items?f=json&bbox=%.3f,%.3f,%.3f,%.3f&sortby=-observation_datetime&limit=1",
            cfg_.mainCity.lon - 0.6, cfg_.mainCity.lat - 0.5,
            cfg_.mainCity.lon + 0.6, cfg_.mainCity.lat + 0.5);
        json::Value doc = HttpClient::getJson(url, 5000);
        if (doc.isObject() && doc.get("features").isArray() && doc.get("features").size() > 0) {
            aqhi = doc.get("features").at(0).get("properties").get("aqhi").asNumber(2.0);
            gotEcccAq = true;
        } else {
            std::snprintf(url, sizeof(url),
                "https://api.weather.gc.ca/collections/aqhi-forecasts-realtime/items?f=json&bbox=%.3f,%.3f,%.3f,%.3f&sortby=-publication_datetime&limit=1",
                cfg_.mainCity.lon - 0.6, cfg_.mainCity.lat - 0.5,
                cfg_.mainCity.lon + 0.6, cfg_.mainCity.lat + 0.5);
            doc = HttpClient::getJson(url, 5000);
            if (doc.isObject() && doc.get("features").isArray() && doc.get("features").size() > 0) {
                aqhi = doc.get("features").at(0).get("properties").get("aqhi").asNumber(2.0);
                gotEcccAq = true;
            }
        }
    }

    if (!gotEcccAq) {
        char url[512];
        std::snprintf(url, sizeof(url),
            "https://air-quality-api.open-meteo.com/v1/air-quality?latitude=%.4f&longitude=%.4f"
            "&current=us_aqi,pm2_5,ozone,nitrogen_dioxide&timezone=auto",
            cfg_.mainCity.lat, cfg_.mainCity.lon);
        long status = 0;
        json::Value om = HttpClient::getJson(url, 6000, &status);
        if (status >= 200 && status < 300 && om.isObject() && om.get("current").isObject()) {
            const auto& cur = om.get("current");
            double aqi = cur.get("us_aqi").asNumber(25.0);
            if (aqi <= 50.0) aqhi = 2.0;
            else if (aqi <= 100.0) aqhi = 5.0;
            else if (aqi <= 150.0) aqhi = 7.0;
            else if (aqi <= 200.0) aqhi = 9.0;
            else aqhi = 11.0;

            if (cur.get("pm2_5").asNumber(0.0) >= 12.0) pollutants.push_back("Particules fines (PM2.5)");
            if (cur.get("ozone").asNumber(0.0) >= 100.0) pollutants.push_back("Ozone (O3)");
            if (cur.get("nitrogen_dioxide").asNumber(0.0) >= 50.0) pollutants.push_back("Dioxyde d'azote (NO2)");
        }
    }

    snap.airQuality.rawAqhi = aqhi;
    if (aqhi <= 3.0) {
        snap.airQuality.categoryIndex = 1;
        snap.airQuality.categoryName = "BON";
        snap.airQuality.pollutants = {"Aucun"};
    } else if (aqhi <= 6.0) {
        snap.airQuality.categoryIndex = 2;
        snap.airQuality.categoryName = "MODÉRÉ";
        snap.airQuality.pollutants = pollutants.empty()
            ? std::vector<std::string>{"Particules fines (PM2.5)", "Ozone (O3)"} : pollutants;
    } else if (aqhi <= 8.0) {
        snap.airQuality.categoryIndex = 3;
        snap.airQuality.categoryName = "GROUPES SENSIBLES";
        snap.airQuality.pollutants = pollutants.empty()
            ? std::vector<std::string>{"Particules fines (PM2.5)", "Ozone (O3)", "Dioxyde d'azote (NO2)"} : pollutants;
    } else if (aqhi <= 10.0) {
        snap.airQuality.categoryIndex = 4;
        snap.airQuality.categoryName = "DANGEREUX";
        snap.airQuality.pollutants = pollutants.empty()
            ? std::vector<std::string>{"Particules fines (PM2.5)", "Ozone (O3)"} : pollutants;
    } else {
        snap.airQuality.categoryIndex = 5;
        snap.airQuality.categoryName = "EXTRÊME";
        snap.airQuality.pollutants = pollutants.empty()
            ? std::vector<std::string>{"Particules fines (PM2.5)", "Ozone (O3)"} : pollutants;
    }
}

void WeatherService::applySuppressionRulesLocked(std::vector<WeatherAlert>& alerts) const {
    int64_t now = nowMs();
    alerts.erase(std::remove_if(alerts.begin(), alerts.end(), [&](const WeatherAlert& a) {
        std::string normName = TextRenderer::toLowerFr(trim(a.name));
        for (const auto& r : suppressionRules_) {
            if (r.mode == "instance" && r.key == a.key) return true;
            if (r.mode == "type-timed" && r.untilMs <= now) continue;
            if (r.mode != "instance" && TextRenderer::toLowerFr(trim(r.type)) == normName) return true;
        }
        return false;
    }), alerts.end());
}

void WeatherService::fetchAlerts(WeatherSnapshot& snap) {
    // If alert test is active, keep test alerts
    {
        std::lock_guard<std::mutex> lk(snapMu_);
        if (alertTestActive_) {
            if (alertTestExpiresAtMs_ > 0 && nowMs() >= alertTestExpiresAtMs_) {
                alertTestActive_ = false;
            } else {
                snap.activeAlerts = snapPtr_->activeAlerts;
                return;
            }
        }
    }

    std::vector<CityCoord> targets;
    targets.push_back(cfg_.mainCity);
    for (const auto& c : cfg_.eightCities) targets.push_back(c);

    std::map<std::string, WeatherAlert> grouped;
    int64_t now = nowMs();
    bool anyHttpOk = false;

    if (!targets.empty()) {
        double minLon = targets[0].lon, maxLon = targets[0].lon;
        double minLat = targets[0].lat, maxLat = targets[0].lat;
        for (const auto& c : targets) {
            minLon = std::min(minLon, c.lon);
            maxLon = std::max(maxLon, c.lon);
            minLat = std::min(minLat, c.lat);
            maxLat = std::max(maxLat, c.lat);
        }

        char url[512];
        std::snprintf(url, sizeof(url),
            "https://api.weather.gc.ca/collections/weather-alerts/items?f=json&lang=fr&limit=100&bbox=%.4f,%.4f,%.4f,%.4f",
            minLon - 0.05, minLat - 0.05, maxLon + 0.05, maxLat + 0.05);
        long httpStatus = 0;
        json::Value doc = HttpClient::getJson(url, 6000, &httpStatus);
        if (httpStatus >= 200 && httpStatus < 300 && doc.isObject() && doc.get("features").isArray()) {
            anyHttpOk = true;
            for (const auto& feat : doc.get("features").arr) {
                const auto& p = feat.get("properties");
                std::string statusEn = toLowerAscii(p.get("status_en").asString());
                if (statusEn == "ended" || statusEn == "cancelled" || statusEn == "canceled") continue;

                int64_t expMs = parseIsoEpochMs(p.get("event_end_datetime").asString());
                if (expMs == 0) expMs = parseIsoEpochMs(p.get("expiration_datetime").asString());
                if (expMs > 0 && expMs <= now) continue;

                // Extract GeoJSON Polygon / MultiPolygon rings first so we can match targets
                std::vector<GeoRing> rings;
                const auto& geom = feat.get("geometry");
                if (geom.isObject()) {
                    std::string gtype = geom.get("type").asString();
                    const auto& coords = geom.get("coordinates");
                    auto extractRing = [&](const json::Value& ringArr) {
                        GeoRing gr;
                        if (!ringArr.isArray()) return;
                        for (const auto& pt : ringArr.arr) {
                            if (pt.isArray() && pt.size() >= 2) {
                                gr.lonLat.emplace_back(pt.at(0).asNumber(), pt.at(1).asNumber());
                            }
                        }
                        if (gr.lonLat.size() >= 3) rings.push_back(std::move(gr));
                    };
                    if (gtype == "Polygon" && coords.isArray() && coords.size() > 0) {
                        extractRing(coords.at(0));
                    } else if (gtype == "MultiPolygon" && coords.isArray()) {
                        for (const auto& poly : coords.arr) {
                            if (poly.isArray() && poly.size() > 0) extractRing(poly.at(0));
                        }
                    }
                }

                std::vector<const CityCoord*> matchedCities;
                if (!rings.empty()) {
                    for (const auto& city : targets) {
                        for (const auto& gr : rings) {
                            if (pointInRing(city.lon, city.lat, gr)) {
                                matchedCities.push_back(&city);
                                break;
                            }
                        }
                    }
                } else {
                    // No polygon geometry: keep alert matched to main city if name mentions it, else fallback tolerance
                    std::string featAreaLo = TextRenderer::toLowerFr(p.get("feature_name_fr").asString());
                    for (const auto& city : targets) {
                        if (!featAreaLo.empty() && featAreaLo.find(TextRenderer::toLowerFr(city.displayName)) != std::string::npos) {
                            matchedCities.push_back(&city);
                        }
                    }
                    if (matchedCities.empty() && feat.get("geometry").isObject() &&
                        feat.get("geometry").get("type").asString() == "Point") {
                        const auto& cArr = feat.get("geometry").get("coordinates");
                        if (cArr.isArray() && cArr.size() >= 2) {
                            double plon = cArr.at(0).asNumber();
                            double plat = cArr.at(1).asNumber();
                            for (const auto& city : targets) {
                                if (std::fabs(city.lon - plon) <= 0.08 && std::fabs(city.lat - plat) <= 0.08) {
                                    matchedCities.push_back(&city);
                                }
                            }
                        }
                    }
                }
                if (matchedCities.empty()) continue;

                std::string alertType = toLowerAscii(p.get("alert_type").asString());
                std::string riskFr = p.get("risk_colour_fr").asString();
                std::string riskEn = toLowerAscii(p.get("risk_colour_en").asString());
                std::string shortFr = p.get("alert_short_name_fr").asString();
                std::string nameFr = p.get("alert_name_fr").asString(shortFr);
                if (nameFr.empty()) continue;

                std::string displayName = nameFr;
                if (alertType == "warning" && !riskFr.empty() && !shortFr.empty()) {
                    displayName = "Avertissement " + riskFr + " - " + shortFr;
                }

                std::string desc = filterBoilerplateFr(p.get("alert_text_fr").asString(p.get("alert_text_en").asString()));
                std::string groupKey = displayName + "|" + desc.substr(0, 120);

                for (const CityCoord* cityPtr : matchedCities) {
                    const auto& city = *cityPtr;
                    std::string area = p.get("feature_name_fr").asString(city.displayName);
                    auto it = grouped.find(groupKey);
                    if (it == grouped.end()) {
                        WeatherAlert wa;
                        wa.key = groupKey;
                        wa.name = displayName;
                        wa.rawName = nameFr;
                        wa.description = desc;
                        wa.area = area;
                        wa.cityName = city.displayName;
                        wa.expiresAtMs = expMs;

                        // Lookup warningSettings
                        std::string loName = TextRenderer::toLowerFr(nameFr);
                        auto wsIt = warningSettings_.find(loName);
                        if (wsIt != warningSettings_.end()) {
                            if (!wsIt->second.included) break;
                            wa.priority = wsIt->second.priority;
                            wa.severe = wsIt->second.severe;
                            wa.color = wsIt->second.color;
                            wa.narration = wsIt->second.narration;
                        } else {
                            wa.priority = (alertType == "warning") ? 25.0 : 44.0;
                            wa.color = (riskEn == "red" || riskEn == "orange" || alertType == "warning") ? "red" : "yellow";
                            wa.severe = (wa.color == "red");
                        }
                        if (!riskEn.empty()) {
                            if (riskEn == "red" || riskEn == "orange") { wa.color = riskEn; wa.severe = true; }
                            else if (riskEn == "yellow") { wa.color = "yellow"; wa.severe = false; }
                        }

                        wa.polygons = rings;
                        if (wa.polygons.empty()) {
                            wa.polygons.push_back(makeSyntheticPolygon(city.lat, city.lon));
                        }
                        grouped[groupKey] = std::move(wa);
                    } else {
                        if (it->second.area.find(area) == std::string::npos) {
                            it->second.area += ", " + area;
                        }
                        if (it->second.cityName.find(city.displayName) == std::string::npos) {
                            it->second.cityName += ", " + city.displayName;
                        }
                        if (expMs > it->second.expiresAtMs) it->second.expiresAtMs = expMs;
                    }
                }
            }
        }
    }

    if (!anyHttpOk) {
        // Transient ECCC network failure: preserve prior non-expired alerts rather than flapping clear/re-fetch
        std::lock_guard<std::mutex> lk(snapMu_);
        std::vector<WeatherAlert> preserved = rawFetchedAlerts_;
        preserved.erase(std::remove_if(preserved.begin(), preserved.end(),
            [now](const WeatherAlert& a) { return a.expiresAtMs > 0 && a.expiresAtMs <= now; }),
            preserved.end());
        rawFetchedAlerts_ = preserved;
        applySuppressionRulesLocked(preserved);
        snap.activeAlerts = std::move(preserved);
        return;
    }

    std::vector<WeatherAlert> list;
    for (auto& [k, a] : grouped) list.push_back(std::move(a));
    std::sort(list.begin(), list.end(), [](const WeatherAlert& a, const WeatherAlert& b) {
        return a.priority < b.priority;
    });

    // Report raw alerts to backend /api/alerts/report & update suppression rules
    if (!cfg_.apiBaseUrl.empty()) {
        json::Value payload = json::Value::object();
        json::Value arr = json::Value::array();
        for (const auto& a : list) {
            json::Value o = json::Value::object();
            o["key"] = a.key;
            o["name"] = a.name;
            o["description"] = a.description.substr(0, 1500);
            o["cityName"] = a.cityName;
            o["expiresAt"] = static_cast<double>(a.expiresAtMs);
            o["priority"] = a.priority;
            o["severe"] = a.severe;
            o["color"] = a.color;
            arr.push(std::move(o));
        }
        payload["alerts"] = std::move(arr);
        HttpResponse resp = HttpClient::postJson(cfg_.apiBaseUrl + "/api/alerts/report", payload.dump(), 2500);
        if (resp.ok() && !resp.body.empty()) {
            json::Value fdoc = json::parse(resp.text());
            if (fdoc.isObject() && fdoc.get("rules").isArray()) {
                std::lock_guard<std::mutex> lk(snapMu_);
                filterVersion_ = fdoc.get("version").asInt64(filterVersion_);
                suppressionRules_.clear();
                for (const auto& r : fdoc.get("rules").arr) {
                    SuppressionRule sr;
                    sr.id = r.get("id").asString();
                    sr.mode = r.get("mode").asString();
                    sr.key = r.get("key").asString();
                    sr.type = r.get("type").asString();
                    sr.untilMs = r.get("until").asInt64(0);
                    suppressionRules_.push_back(std::move(sr));
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(snapMu_);
        rawFetchedAlerts_ = list;
        applySuppressionRulesLocked(list);
    }
    snap.activeAlerts = std::move(list);
}

std::vector<WeatherAlert> WeatherService::buildTestAlerts(const std::string& mode, const std::string& type, int durationSec) const {
    std::vector<WeatherAlert> out;
    int64_t expMs = (durationSec > 0) ? (nowMs() + durationSec * 1000LL) : 0;

    auto makeAlert = [&](const std::string& title, const std::string& desc,
                         const CityCoord& city, double prio, bool severe, const std::string& col) {
        WeatherAlert a;
        a.key = title + "|test";
        a.name = title;
        a.rawName = title;
        a.headline = "TEST DU SYSTÈME D'ALERTE MÉTÉOROLOGIQUE";
        a.description = desc;
        a.area = city.displayName + ", QC";
        a.cityName = city.displayName;
        a.priority = prio;
        a.severe = severe;
        a.color = col;
        a.expiresAtMs = expMs;
        a.isTest = true;
        a.polygons.push_back(makeSyntheticPolygon(city.lat, city.lon, 0.32));
        out.push_back(std::move(a));
    };

    if (mode == "quebec") {
        makeAlert("Alerte Québec En Alerte — Tornade",
                  "Quoi : Ceci est un test du système Québec En Alerte pour une tornade imminente. "
                  "Quand : En vigueur immédiatement. "
                  "Impacts : Danger extrême pour la sécurité publique. Mettez-vous immédiatement à l'abri au sous-sol.",
                  cfg_.mainCity, 1.0, true, "red");
        if (!cfg_.eightCities.empty()) {
            makeAlert("Avertissement d'orage violent",
                      "Quoi : Orages violents pouvant produire des rafales de 100 km/h et de la grosse grêle. "
                      "Quand : Cet après-midi et ce soir. "
                      "Conseils : Rentrez à l'intérieur dès que vous entendez le tonnerre.",
                      cfg_.eightCities[0], 4.0, true, "red");
        }
    } else if (mode == "all") {
        makeAlert("Avertissement de tornade",
                  "Quoi : Simulation d'avertissement de tornade. Des conditions propices à la formation d'une tornade sont observées.",
                  cfg_.mainCity, 2.0, true, "red");
        CityCoord c1 = cfg_.eightCities.size() > 0 ? cfg_.eightCities[0] : cfg_.mainCity;
        CityCoord c2 = cfg_.eightCities.size() > 1 ? cfg_.eightCities[1] : cfg_.mainCity;
        makeAlert("Avertissement d'orage violent",
                  "Quoi : Simulation d'orage violent avec vents destructeurs et fortes pluies torrentielles.",
                  c1, 4.0, true, "red");
        makeAlert("Avertissement de tempête hivernale",
                  "Quoi : Accumulation rapide de 25 à 40 cm de neige accompagnée de poudrerie généralisée.",
                  c2, 25.0, true, "red");
    } else {
        std::string lo = TextRenderer::toLowerFr(type);
        std::string resolved = type.empty() ? "Avertissement de tornade" : type;
        auto ait = alertAliases_.find(lo);
        if (ait != alertAliases_.end()) resolved = ait->second;
        auto fit = alertNameFr_.find(TextRenderer::toLowerFr(resolved));
        if (fit != alertNameFr_.end()) resolved = fit->second;
        bool sev = isAlertSevere(resolved, "");
        makeAlert(resolved,
                  "Quoi : Simulation d'alerte météorologique (" + resolved + ") pour le secteur de " + cfg_.mainCity.displayName + ". "
                  "Quand : En vigueur maintenant. "
                  "Impacts : Suivez les consignes de sécurité locales.",
                  cfg_.mainCity, sev ? 2.0 : 44.0, sev, sev ? "red" : "yellow");
    }
    return out;
}

void WeatherService::triggerAlertTest(const std::string& mode, const std::string& type, bool /*includeCrawl*/, int durationSec) {
    auto alerts = buildTestAlerts(mode, type, durationSec);
    {
        std::lock_guard<std::mutex> lk(snapMu_);
        alertTestActive_ = true;
        alertTestMode_ = mode;
        alertTestType_ = type;
        alertTestExpiresAtMs_ = durationSec > 0 ? (nowMs() + durationSec * 1000LL) : 0;
        auto updated = std::make_shared<WeatherSnapshot>(*snapPtr_);
        updated->activeAlerts = std::move(alerts);
        snapPtr_ = std::move(updated);
    }
    if (cbs_.onAlertsChanged) cbs_.onAlertsChanged();
}

void WeatherService::clearAlertTest() {
    {
        std::lock_guard<std::mutex> lk(snapMu_);
        alertTestActive_ = false;
        alertTestExpiresAtMs_ = 0;
        auto updated = std::make_shared<WeatherSnapshot>(*snapPtr_);
        updated->activeAlerts = rawFetchedAlerts_;
        applySuppressionRulesLocked(updated->activeAlerts);
        snapPtr_ = std::move(updated);
    }
    if (cbs_.onAlertsChanged) cbs_.onAlertsChanged();
}

void WeatherService::fetchCirculation(WeatherSnapshot& snap) {
    if (!cfg_.appearance.circulationVisible || cfg_.appearance.circulationFeedUrl.empty()) {
        snap.circulationItems.clear();
        snap.circulationFetchedOk = true;
        return;
    }

    const std::string& feedUrl = cfg_.appearance.circulationFeedUrl;
    std::vector<std::string> parsed;

    // 1. Try direct RSS XML fetch from configured URL
    HttpResponse resp = HttpClient::get(feedUrl, 7000);
    if (resp.ok() && !resp.body.empty()) {
        std::string rawXml(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
        std::string xml = ensureUtf8FromXml(rawXml);
        std::string low = toLowerAscii(xml);
        if (low.find("<rss") != std::string::npos || low.find("<item") != std::string::npos) {
            parsed = parseRssCirculationItems(xml);
            snap.circulationItems = std::move(parsed);
            snap.circulationFetchedOk = true;
            std::fprintf(stderr, "[WeatherService] Circulation RSS loaded (%zu items)\n",
                         snap.circulationItems.size());
            if (!snap.circulationItems.empty()) {
                std::fprintf(stderr, "[WeatherService] Circulation sample: %s\n",
                             snap.circulationItems[0].c_str());
            }
            return;
        }
    }

    // 2. Fallback for quebec511.info (which may gate direct RSS with a Cloudflare challenge):
    //    Query official public MTMD / Québec 511 WFS Open Data (ms:evenements + ms:chantiers_mtmdet)
    //    filtered by the exact same routes & region from the configured RSS URL.
    if (toLowerAscii(feedUrl).find("quebec511.info") == std::string::npos) {
        std::fprintf(stderr, "[WeatherService] Circulation feed fetch failed (HTTP %ld)\n", resp.status);
        snap.circulationFetchedOk = false;
        return;
    }

    std::unordered_set<std::string> routeFilter;
    std::string routesParam = parseQueryParam(feedUrl, "routes");
    {
        size_t pos = 0;
        while (pos < routesParam.size()) {
            size_t sep = routesParam.find_first_of(";,", pos);
            if (sep == std::string::npos) sep = routesParam.size();
            std::string tok = trim(routesParam.substr(pos, sep - pos));
            if (!tok.empty()) routeFilter.insert(tok);
            pos = sep + 1;
        }
    }
    std::string regnParam = trim(parseQueryParam(feedUrl, "regn"));
    bool filterMontreal = (regnParam == "13000" || regnParam == "06" || regnParam == "6");

    std::vector<std::string> eventsList;
    std::vector<std::string> majorWorkList;
    std::vector<std::string> minorWorkList;
    std::unordered_set<std::string> seen;
    bool anyWfsOk = false;

    auto routeMatches = [&](const std::string& r) -> bool {
        if (routeFilter.empty()) return true;
        return routeFilter.count(r) > 0;
    };

    auto bboxInMontreal = [](const json::Value& feat) -> bool {
        const auto& bb = feat.get("bbox");
        if (!bb.isArray() || bb.arr.size() < 4) return false;
        double lon = bb.arr[0].asNumber(0.0);
        double lat = bb.arr[1].asNumber(0.0);
        return (lon >= -74.05 && lon <= -73.40 && lat >= 45.38 && lat <= 45.75);
    };

    // 2a. Real-time road warnings / events (ms:evenements)
    {
        long st = 0;
        json::Value evDoc = HttpClient::getJson(
            "https://ws.mapserver.transports.gouv.qc.ca/swtq?service=wfs&version=2.0.0"
            "&request=getfeature&typename=ms:evenements&srsname=EPSG:4326&outputformat=geojson",
            10000, &st);
        if (st >= 200 && st < 300 && evDoc.get("features").isArray()) {
            anyWfsOk = true;
            for (const auto& feat : evDoc.get("features").arr) {
                const auto& p = feat.get("properties");
                if (!p.isObject()) continue;
                std::string route = trim(p.get("numeroRoute").asString());
                std::string regs = p.get("regionsDiffusion").asString() + " " + p.get("regions").asString();
                if (filterMontreal) {
                    bool inReg = (regs.find("Montréal") != std::string::npos ||
                                  regs.find("Montreal") != std::string::npos ||
                                  bboxInMontreal(feat));
                    if (!inReg) continue;
                }
                if (!route.empty() && !routeMatches(route)) continue;
                if (route.empty() && !routeFilter.empty() && !filterMontreal) continue;

                std::string dir = cleanFeedText(p.get("direction").asString());
                std::string entrave = cleanFeedText(p.get("entrave").asString());
                std::string loc = cleanFeedText(p.get("localisation").asString());
                std::string muni = cleanFeedText(p.get("municipalite").asString());

                std::string prefix = formatQcRouteLabel(route);
                if (!prefix.empty() && !dir.empty()) prefix += " " + TextRenderer::toUpperFr(dir);
                else if (prefix.empty() && !muni.empty()) prefix = muni;

                std::string line;
                if (!prefix.empty()) line = prefix + " : ";
                if (!entrave.empty()) {
                    line += entrave;
                    if (!loc.empty()) line += " — " + loc;
                } else {
                    line += loc;
                }
                line = truncateUtf8(cleanFeedText(line), 220);
                if (!line.empty() && seen.insert(line).second) {
                    eventsList.push_back(std::move(line));
                }
            }
        }
    }

    // 2b. Active roadworks & closures (ms:chantiers_mtmdet)
    {
        long st = 0;
        json::Value chDoc = HttpClient::getJson(
            "https://ws.mapserver.transports.gouv.qc.ca/swtq?service=wfs&version=2.0.0"
            "&request=getfeature&typename=ms:chantiers_mtmdet&srsname=EPSG:4326&outputformat=geojson",
            12000, &st);
        if (st >= 200 && st < 300 && chDoc.get("features").isArray()) {
            anyWfsOk = true;
            for (const auto& feat : chDoc.get("features").arr) {
                const auto& p = feat.get("properties");
                if (!p.isObject()) continue;
                std::string route = trim(p.get("routeAutoroute").asString());
                if (!routeMatches(route)) continue;
                if (filterMontreal && !bboxInMontreal(feat)) continue;
                if (isMtmdDateExpired(p.get("fin").asString())) continue;

                std::string dir = cleanFeedText(p.get("direction").asString());
                std::string loc = cleanFeedText(p.get("localisation").asString());
                std::string entrave = cleanFeedText(p.get("entrave").asString());
                std::string eType = toLowerAscii(p.get("entraveType").asString());
                bool isMajor = (eType.find("majeure") != std::string::npos);

                std::string prefix = formatQcRouteLabel(route);
                if (!prefix.empty() && !dir.empty()) prefix += " " + TextRenderer::toUpperFr(dir);

                std::string line;
                if (!prefix.empty()) line = prefix + " : ";
                if (!loc.empty()) line += loc;
                if (!entrave.empty()) {
                    if (!loc.empty()) line += " — ";
                    line += entrave;
                }
                line = truncateUtf8(cleanFeedText(line), 210);
                if (!line.empty() && seen.insert(line).second) {
                    if (isMajor) majorWorkList.push_back(std::move(line));
                    else minorWorkList.push_back(std::move(line));
                }
            }
        }
    }

    if (anyWfsOk) {
        parsed.reserve(std::min<size_t>(24, eventsList.size() + majorWorkList.size() + minorWorkList.size()));
        auto appendCapped = [&](std::vector<std::string>& src) {
            for (auto& s : src) {
                if (parsed.size() >= 24) break;
                parsed.push_back(std::move(s));
            }
        };
        appendCapped(eventsList);
        appendCapped(majorWorkList);
        appendCapped(minorWorkList);
        snap.circulationItems = std::move(parsed);
        snap.circulationFetchedOk = true;
        std::fprintf(stderr, "[WeatherService] Circulation Québec 511 WFS loaded (%zu items; RSS HTTP %ld)\n",
                     snap.circulationItems.size(), resp.status);
    } else {
        snap.circulationFetchedOk = false;
        std::fprintf(stderr, "[WeatherService] Circulation feed unavailable (RSS HTTP %ld, WFS failed)\n",
                     resp.status);
    }
}

void WeatherService::performFullFetch() {
    std::fprintf(stderr, "[WeatherService] Fetching live ECCC/Open-Meteo weather data for %s...\n", cfg_.mainCity.displayName.c_str());
    auto prevSnap = snapshotPtr();
    auto next = std::make_shared<WeatherSnapshot>(*prevSnap); // preserve prior data on partial failures

    // 1. Run coordinated ECCC station prefetch (deduplicated, max 6 concurrent, circuit-broken)
    //    in parallel with independent metadata threads and circulation.
    std::thread tPrefetch([&]() { prefetchUniqueEcccStations(); });
    std::thread tAlmanac([&]() { fetchAlmanacAndPrecip(*next); });
    std::thread tAqhi([&]() { fetchAirQuality(*next); });
    std::thread tAlerts([&]() { fetchAlerts(*next); });
    std::thread tCirc([&]() { fetchCirculation(*next); });

    tPrefetch.join();
    tAlmanac.join();

    // 2. Populate main city & secondary lists from ECCC cache
    bool gotEcccCurrent = false, gotEcccForecast = false, gotEcccDayparts = false;
    fetchMainCityEcccOrTwc(*next, gotEcccCurrent, gotEcccForecast, gotEcccDayparts);

    std::vector<CityObsSummary> eightNext, regNext, qcNext, caNext, resNext;
    fetchCityList(cfg_.eightCities, eightNext, false);
    fetchCityList(cfg_.regionalForecasts, regNext, true);
    fetchCityList(cfg_.quebecCities, qcNext, true);
    fetchCityList(cfg_.canadaCities, caNext, true);
    fetchCityList(cfg_.resortCities, resNext, true);
    fetchQuebecWeekAhead(*next);
    fetchMapCities(*next);

    // 3. Collect all unique (lat, lon) coords missing valid ECCC obs or 7-day forecast
    std::unordered_set<std::string> missingSeen;
    std::vector<CityCoord> missingCoords;
    bool needWeekAheadOm = false;

    auto addMissing = [&](const std::string& name, const std::string& extra, double lat, double lon) {
        std::string key = coordKey(lat, lon);
        if (missingSeen.insert(key).second) {
            CityCoord cc;
            cc.displayName = name;
            cc.extraName = extra;
            cc.lat = lat;
            cc.lon = lon;
            missingCoords.push_back(std::move(cc));
        }
    };

    size_t ecccObsOk = 0, omObsFilled = 0;
    auto collectMissingObs = [&](const std::vector<CityObsSummary>& list) {
        for (const auto& c : list) {
            if (c.valid) ecccObsOk++;
            else addMissing(c.displayName, c.extraName, c.lat, c.lon);
        }
    };
    collectMissingObs(eightNext);
    collectMissingObs(regNext);
    collectMissingObs(qcNext);
    collectMissingObs(caNext);
    collectMissingObs(resNext);

    for (const auto& mw : next->mapCities) {
        if (!mw.valid) addMissing(mw.name, "", mw.lat, mw.lon);
    }

    // Check quebecWeekAhead targets
    std::vector<CityCoord> weekTargets;
    weekTargets.push_back(cfg_.mainCity);
    for (const auto& c : cfg_.eightCities) {
        if (weekTargets.size() >= 8) break;
        if (c.displayName != cfg_.mainCity.displayName) weekTargets.push_back(c);
    }
    for (size_t i = 0; i < weekTargets.size(); ++i) {
        if (i >= next->quebecWeekAhead.size() || next->quebecWeekAhead[i].days.empty()) {
            needWeekAheadOm = true;
            addMissing(weekTargets[i].displayName, weekTargets[i].extraName,
                       weekTargets[i].lat, weekTargets[i].lon);
        }
    }

    // 4. Fetch Open-Meteo batch fallback for all missing coordinates
    std::unordered_map<std::string, OpenMeteoCityData> omMap;
    if (!missingCoords.empty()) {
        fetchOpenMeteoBatch(missingCoords, omMap, needWeekAheadOm);
    }

    // Fill missing obs from Open-Meteo, else preserve previous valid entry from prevSnap
    auto mergeObsList = [&](std::vector<CityObsSummary>& dst, const std::vector<CityObsSummary>& prevList) {
        std::unordered_map<std::string, const CityObsSummary*> prevByName;
        for (const auto& pc : prevList) {
            if (pc.valid) prevByName[pc.displayName] = &pc;
        }
        for (auto& c : dst) {
            if (c.valid) continue;
            auto omIt = omMap.find(coordKey(c.lat, c.lon));
            if (omIt != omMap.end() && omIt->second.hasObs) {
                std::string keepName = c.displayName;
                std::string keepExtra = c.extraName;
                c = omIt->second.obs;
                c.displayName = std::move(keepName);
                c.extraName = std::move(keepExtra);
                omObsFilled++;
                continue;
            }
            auto pIt = prevByName.find(c.displayName);
            if (pIt != prevByName.end()) {
                c = *pIt->second;
            }
        }
    };

    mergeObsList(eightNext, prevSnap->eightCities);
    mergeObsList(regNext, prevSnap->regionalForecasts);
    mergeObsList(qcNext, prevSnap->quebecCities);
    mergeObsList(caNext, prevSnap->canadaCities);
    mergeObsList(resNext, prevSnap->resortCities);

    next->eightCities = std::move(eightNext);
    next->regionalForecasts = std::move(regNext);
    next->quebecCities = std::move(qcNext);
    next->canadaCities = std::move(caNext);
    next->resortCities = std::move(resNext);

    // Fill missing quebecWeekAhead from Open-Meteo or prevSnap
    {
        std::unordered_map<std::string, const CityWeekAhead*> prevWeekByName;
        for (const auto& pw : prevSnap->quebecWeekAhead) {
            if (!pw.days.empty()) prevWeekByName[pw.cityName] = &pw;
        }
        for (size_t i = 0; i < weekTargets.size() && i < next->quebecWeekAhead.size(); ++i) {
            auto& cwa = next->quebecWeekAhead[i];
            if (!cwa.days.empty()) continue;
            auto omIt = omMap.find(coordKey(weekTargets[i].lat, weekTargets[i].lon));
            if (omIt != omMap.end() && omIt->second.hasWeek) {
                cwa.days = omIt->second.weekAhead;
                continue;
            }
            auto pIt = prevWeekByName.find(cwa.cityName);
            if (pIt != prevWeekByName.end()) {
                cwa.days = pIt->second->days;
            }
        }
        // Drop any entries that still have no days
        next->quebecWeekAhead.erase(
            std::remove_if(next->quebecWeekAhead.begin(), next->quebecWeekAhead.end(),
                           [](const CityWeekAhead& w) { return w.days.empty(); }),
            next->quebecWeekAhead.end());
    }

    // Fill missing mapCities from Open-Meteo or prevSnap
    {
        std::unordered_map<std::string, const MapCityWeather*> prevMapByName;
        for (const auto& pm : prevSnap->mapCities) {
            if (pm.valid) prevMapByName[pm.name] = &pm;
        }
        for (auto& mw : next->mapCities) {
            if (mw.valid) continue;
            auto omIt = omMap.find(coordKey(mw.lat, mw.lon));
            if (omIt != omMap.end() && omIt->second.hasObs) {
                mw.valid = true;
                mw.currentTemp = omIt->second.obs.temp;
                mw.currentIcon = omIt->second.obs.iconCode;
                mw.forecastTemp = omIt->second.mapForecastTemp;
                mw.forecastIcon = omIt->second.mapForecastIcon;
                while (mw.forecastTemp.size() < 2) {
                    mw.forecastTemp.push_back(mw.currentTemp);
                    mw.forecastIcon.push_back(mw.currentIcon);
                }
                continue;
            }
            auto pIt = prevMapByName.find(mw.name);
            if (pIt != prevMapByName.end()) {
                mw = *pIt->second;
            }
        }
    }

    // Wait for metadata & circulation before checking almanac yesterday fallback
    tAqhi.join();
    tAlerts.join();
    tCirc.join();

    bool needMainAlmanacYesterday = (next->almanac.yesterdayHigh == "--");
    if (!gotEcccCurrent || !gotEcccForecast || !gotEcccDayparts || needMainAlmanacYesterday) {
        fetchMainCityFromOpenMeteo(*next, !gotEcccCurrent, !gotEcccForecast, !gotEcccDayparts, needMainAlmanacYesterday);
    }

    next->ready = true;
    next->fetchError = !next->current.hasTemp;
    next->lastUpdatedStr = formatCurrentTimeStr();
    next->lastUpdatedEpochMs = nowMs();

    auto countValid = [](const std::vector<CityObsSummary>& list) {
        size_t ok = 0;
        for (const auto& c : list) if (c.valid) ok++;
        return ok;
    };

    bool alertListChanged = false;
    std::shared_ptr<const WeatherSnapshot> published;
    {
        std::lock_guard<std::mutex> lk(snapMu_);
        if (alertTestActive_) {
            next->activeAlerts = snapPtr_->activeAlerts;
        }
        alertListChanged = alertsDiffer(snapPtr_->activeAlerts, next->activeAlerts);
        published = next;
        snapPtr_ = std::move(next);
    }
    std::fprintf(stderr,
        "[WeatherService] Weather update complete (%s, %d°C, %s, eight=%zu/%zu, qc=%zu/%zu, ecccObs=%zu, omFallback=%zu, %zu alerts, %zu circulation)\n",
        published->current.cityName.c_str(), published->current.temp,
        published->current.condition.c_str(),
        countValid(published->eightCities), published->eightCities.size(),
        countValid(published->quebecCities), published->quebecCities.size(),
        ecccObsOk, omObsFilled,
        published->activeAlerts.size(), published->circulationItems.size());
    if (alertListChanged && cbs_.onAlertsChanged) {
        cbs_.onAlertsChanged();
    }
}

void WeatherService::fetchOnceSync() {
    performFullFetch();
}

void WeatherService::fetchLoop() {
    while (running_) {
        performFullFetch();
        int intervalSec = std::max(60, cfg_.fetchIntervalMinutes * 60);
        for (int i = 0; i < intervalSec * 4 && running_; ++i) {
            if (forceFetch_.exchange(false)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }
}

void WeatherService::pollLoop() {
    int64_t lastForecastId = -1;
    int64_t lastMsgId = -1;
    int64_t lastRefreshId = -1;
    int64_t lastAlertId = -1;
    int consecutiveOffline = 0;
    bool isOffline = false;
    int tick = 0;

    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        if (!running_) break;
        tick++;

        // 1. Alert expiration check every second (MUST release snapMu_ before invoking callback!)
        {
            bool changed = false;
            int64_t now = nowMs();
            {
                std::lock_guard<std::mutex> lk(snapMu_);
                const auto& curAlerts = snapPtr_->activeAlerts;
                bool anyExpired = false;
                for (const auto& a : curAlerts) {
                    if (a.expiresAtMs > 0 && a.expiresAtMs <= now) {
                        anyExpired = true;
                        break;
                    }
                }
                if (anyExpired) {
                    auto updated = std::make_shared<WeatherSnapshot>(*snapPtr_);
                    updated->activeAlerts.erase(std::remove_if(updated->activeAlerts.begin(), updated->activeAlerts.end(),
                        [now](const WeatherAlert& a) { return a.expiresAtMs > 0 && a.expiresAtMs <= now; }),
                        updated->activeAlerts.end());
                    if (updated->activeAlerts.empty()) alertTestActive_ = false;
                    snapPtr_ = std::move(updated);
                    changed = true;
                }
            }
            if (changed && cbs_.onAlertsChanged) cbs_.onAlertsChanged();
        }

        if (cfg_.apiBaseUrl.empty()) continue;

        // 2. Poll /api/forecast (1s)
        {
            long status = 0;
            json::Value fc = HttpClient::getJson(cfg_.apiBaseUrl + "/api/forecast", 1200, &status);
            if (status >= 200 && status < 300 && fc.isObject()) {
                bool standby = fc.get("standby").asBool(false);
                if (standby) {
                    if (!isOffline) { isOffline = true; if (cbs_.onStandbyChanged) cbs_.onStandbyChanged(true); }
                } else {
                    consecutiveOffline = 0;
                    if (isOffline) { isOffline = false; if (cbs_.onStandbyChanged) cbs_.onStandbyChanged(false); }
                }
                int64_t id = fc.get("id").asInt64(0);
                std::string action = fc.get("action").asString();
                if (lastForecastId < 0) {
                    lastForecastId = id;
                } else if (id != 0 && id != lastForecastId) {
                    lastForecastId = id;
                    if (action == "start" && cbs_.onForecastStart) cbs_.onForecastStart();
                    else if (action == "stop" && cbs_.onForecastStop) cbs_.onForecastStop();
                }
            } else {
                consecutiveOffline++;
                // Only show standby screen if API was previously reachable or explicitly in IPTV mode
                if (lastForecastId >= 0 && consecutiveOffline >= 3 && !isOffline) {
                    isOffline = true;
                    if (cbs_.onStandbyChanged) cbs_.onStandbyChanged(true);
                }
            }
        }

        // 3. Poll /api/message (1s)
        {
            long status = 0;
            json::Value msg = HttpClient::getJson(cfg_.apiBaseUrl + "/api/message", 1000, &status);
            if (status >= 200 && status < 300 && msg.isObject()) {
                int64_t id = msg.get("id").asInt64(0);
                if (lastMsgId < 0) lastMsgId = id;
                else if (id != 0 && id != lastMsgId) {
                    lastMsgId = id;
                    std::string act = msg.get("action").asString();
                    if (act == "send" && cbs_.onCustomMessage) cbs_.onCustomMessage(msg.get("text").asString());
                    else if (act == "clear" && cbs_.onClearCustomMessage) cbs_.onClearCustomMessage();
                }
            }
        }

        // 4. Poll /api/refresh (1s)
        {
            long status = 0;
            json::Value ref = HttpClient::getJson(cfg_.apiBaseUrl + "/api/refresh", 1000, &status);
            if (status >= 200 && status < 300 && ref.isObject()) {
                int64_t id = ref.get("id").asInt64(0);
                if (lastRefreshId < 0) lastRefreshId = id;
                else if (id != 0 && id != lastRefreshId) {
                    lastRefreshId = id;
                    std::string act = ref.get("action").asString();
                    if (act == "interpolation") {
                        bool en = ref.get("enabled").asBool(false);
                        cfg_.appearance.smoothRadar = en;
                        if (cbs_.onInterpolationChanged) cbs_.onInterpolationChanged(en);
                    } else if (act == "refresh") {
                        cfg_.load();
                        forceFetch_ = true;
                        if (cbs_.onRefreshConfig) cbs_.onRefreshConfig();
                    }
                }
            }
        }

        // 5. Poll /api/alert (2s)
        if (tick % 2 == 0) {
            long status = 0;
            json::Value al = HttpClient::getJson(cfg_.apiBaseUrl + "/api/alert", 1000, &status);
            if (status >= 200 && status < 300 && al.isObject()) {
                int64_t id = al.get("id").asInt64(0);
                if (lastAlertId < 0) lastAlertId = id;
                else if (id != 0 && id != lastAlertId) {
                    lastAlertId = id;
                    std::string act = al.get("action").asString();
                    if (act == "clear") {
                        clearAlertTest();
                    } else if (act == "trigger" || act == "quebec" || act == "all") {
                        triggerAlertTest(act, al.get("type").asString("tornado"),
                                         al.get("includeCrawl").asBool(true),
                                         al.get("duration").asInt(0));
                    }
                }
            }
        }

        // 6. Poll /api/alerts/filters (3s)
        if (tick % 3 == 0) {
            long status = 0;
            json::Value fl = HttpClient::getJson(cfg_.apiBaseUrl + "/api/alerts/filters", 1000, &status);
            if (status >= 200 && status < 300 && fl.isObject()) {
                int64_t ver = fl.get("version").asInt64(0);
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lk(snapMu_);
                    if (ver != filterVersion_ && fl.get("rules").isArray()) {
                        filterVersion_ = ver;
                        suppressionRules_.clear();
                        for (const auto& r : fl.get("rules").arr) {
                            SuppressionRule sr;
                            sr.id = r.get("id").asString();
                            sr.mode = r.get("mode").asString();
                            sr.key = r.get("key").asString();
                            sr.type = r.get("type").asString();
                            sr.untilMs = r.get("until").asInt64(0);
                            suppressionRules_.push_back(std::move(sr));
                        }
                        if (!alertTestActive_) {
                            auto updated = std::make_shared<WeatherSnapshot>(*snapPtr_);
                            updated->activeAlerts = rawFetchedAlerts_;
                            applySuppressionRulesLocked(updated->activeAlerts);
                            if (alertsDiffer(snapPtr_->activeAlerts, updated->activeAlerts)) {
                                snapPtr_ = std::move(updated);
                                changed = true;
                            }
                        }
                    }
                }
                if (changed && cbs_.onAlertsChanged) cbs_.onAlertsChanged();
            }
        }
    }
}

void WeatherService::start(RemoteControlCallbacks cbs) {
    if (running_.exchange(true)) return;
    cbs_ = std::move(cbs);
    fetchThread_ = std::thread(&WeatherService::fetchLoop, this);
    pollThread_ = std::thread(&WeatherService::pollLoop, this);
}

void WeatherService::stop() {
    if (!running_.exchange(false)) return;
    if (fetchThread_.joinable()) fetchThread_.join();
    if (pollThread_.joinable()) pollThread_.join();
}

void WeatherService::triggerImmediateFetch() {
    forceFetch_ = true;
}

std::shared_ptr<const WeatherSnapshot> WeatherService::snapshotPtr() const {
    std::lock_guard<std::mutex> lk(snapMu_);
    return snapPtr_;
}

WeatherSnapshot WeatherService::snapshot() const {
    return *snapshotPtr();
}

bool WeatherService::lookupCachedWind(const std::string& cityName, double lat, double lon,
                                      int& outSpeedKmh, double& outDirDeg, int& outGustsKmh) const {
    auto snap = snapshotPtr();
    bool metric = cfg_.appearance.isMetric();
    auto toKmh = [metric](int v) { return metric ? v : static_cast<int>(std::llround(v / 0.621371)); };
    std::string loTarget = TextRenderer::toLowerFr(cityName);

    if (TextRenderer::toLowerFr(snap->current.cityName) == loTarget && snap->current.hasTemp) {
        outSpeedKmh = toKmh(snap->current.windSpeed);
        outDirDeg = snap->current.windDeg;
        outGustsKmh = toKmh(snap->current.gusts);
        return true;
    }

    auto search = [&](const std::vector<CityObsSummary>& list) -> bool {
        for (const auto& c : list) {
            if (!c.valid) continue;
            if (TextRenderer::toLowerFr(c.displayName) == loTarget ||
                (std::fabs(c.lat - lat) < 0.08 && std::fabs(c.lon - lon) < 0.08)) {
                outSpeedKmh = toKmh(c.windSpeed);
                outDirDeg = c.windDeg;
                outGustsKmh = toKmh(c.gusts);
                return true;
            }
        }
        return false;
    };

    return search(snap->quebecCities) || search(snap->eightCities) ||
           search(snap->regionalForecasts) || search(snap->canadaCities) ||
           search(snap->resortCities);
}
