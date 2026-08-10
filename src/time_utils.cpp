// Fixed-offset timezone math and deterministic content hashing. Asia/Shanghai
// is a constant UTC+8 with no DST, so every date is computed from UTC plus a
// fixed offset using portable civil-date algorithms (no mktime/timegm and no
// host TZ dependence). Unsupported zones are refused, never guessed.

#include "xui_reporter/time_utils.hpp"

#include <cstdio>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace xui {

namespace {

// Floor division (rounds toward -inf), unlike C++ truncating division. Needed
// so pre-1970 instants and negative local offsets stay correct.
std::int64_t floor_div(std::int64_t a, std::int64_t b) {
    std::int64_t q = a / b;
    if ((a % b) != 0 && ((a < 0) != (b < 0))) {
        --q;
    }
    return q;
}

// Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm).
std::int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= static_cast<int>(m <= 2);
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

// Civil date from days since 1970-01-01.
void civil_from_days(std::int64_t z, int& y, unsigned& m, unsigned& d) {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t yy = static_cast<std::int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y = static_cast<int>(yy + (m <= 2));
}

bool is_leap(int y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

int days_in_month(int y, unsigned m) {
    static const int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && is_leap(y)) {
        return 29;
    }
    return kDays[m - 1];
}

// Parse a strict YYYY-MM-DD string. Throws std::invalid_argument on any
// malformed or non-existent date.
void parse_date(const std::string& s, int& y, unsigned& m, unsigned& d) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') {
        throw std::invalid_argument("malformed date: " + s);
    }
    auto digits = [&s](int a, int b) -> int {
        int v = 0;
        for (int i = a; i < b; ++i) {
            if (s[i] < '0' || s[i] > '9') {
                throw std::invalid_argument("malformed date");
            }
            v = v * 10 + (s[i] - '0');
        }
        return v;
    };
    y = digits(0, 4);
    m = static_cast<unsigned>(digits(5, 7));
    d = static_cast<unsigned>(digits(8, 10));
    if (y < 1 || m < 1 || m > 12 || d < 1 || d > static_cast<unsigned>(days_in_month(y, m))) {
        throw std::invalid_argument("non-existent date: " + s);
    }
}

std::string format_date(int y, unsigned m, unsigned d) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02u", y, m, d);
    return std::string(buf);
}

}  // namespace

std::optional<int> timezone_offset_minutes(std::string_view timezone) {
    if (timezone == "Asia/Shanghai") {
        return 480;
    }
    if (timezone == "UTC" || timezone == "Etc/UTC") {
        return 0;
    }
    return std::nullopt;
}

std::string current_report_date(std::time_t now_epoch, int offset_minutes) {
    const std::int64_t local_seconds =
        static_cast<std::int64_t>(now_epoch) + static_cast<std::int64_t>(offset_minutes) * 60;
    const std::int64_t days = floor_div(local_seconds, 86400);
    int y = 0;
    unsigned m = 0, d = 0;
    civil_from_days(days, y, m, d);
    return format_date(y, m, d);
}

std::time_t scheduled_at_for(const std::string& report_date, int offset_minutes) {
    int y = 0;
    unsigned m = 0, d = 0;
    parse_date(report_date, y, m, d);
    // 08:00 local = (08:00) minus the zone offset, relative to UTC.
    return static_cast<std::time_t>(days_from_civil(y, m, d) * 86400 + 8 * 3600 -
                                    static_cast<std::int64_t>(offset_minutes) * 60);
}

std::string iso8601_utc(std::time_t epoch) {
    const std::int64_t days = floor_div(static_cast<std::int64_t>(epoch), 86400);
    const std::int64_t sod = static_cast<std::int64_t>(epoch) - days * 86400;
    int y = 0;
    unsigned m = 0, d = 0;
    civil_from_days(days, y, m, d);
    const int h = static_cast<int>(sod / 3600);
    const int mi = static_cast<int>((sod % 3600) / 60);
    const int s = static_cast<int>(sod % 60);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02uT%02d:%02d:%02dZ", y, m, d, h, mi, s);
    return std::string(buf);
}

std::string content_hash(std::string_view text) {
    constexpr std::uint32_t k[64] = {
        0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
        0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
        0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
        0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
        0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
        0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
        0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
        0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U};
    auto rotr=[](std::uint32_t v,unsigned n){ return (v >> n) | (v << (32U - n)); };
    std::vector<unsigned char> data(text.begin(), text.end());
    const std::uint64_t bit_length = static_cast<std::uint64_t>(data.size()) * 8U;
    data.push_back(0x80U);
    while ((data.size() % 64U) != 56U) data.push_back(0U);
    for (int i=7;i>=0;--i) data.push_back(static_cast<unsigned char>(bit_length >> (i*8)));
    std::uint32_t h[8]={0x6a09e667U,0xbb67ae85U,0x3c6ef372U,0xa54ff53aU,0x510e527fU,0x9b05688cU,0x1f83d9abU,0x5be0cd19U};
    for (std::size_t offset=0; offset<data.size(); offset+=64) {
        std::uint32_t w[64]{};
        for (int i=0;i<16;++i) w[i]=(static_cast<std::uint32_t>(data[offset+i*4])<<24)|(static_cast<std::uint32_t>(data[offset+i*4+1])<<16)|(static_cast<std::uint32_t>(data[offset+i*4+2])<<8)|data[offset+i*4+3];
        for (int i=16;i<64;++i) { const auto s0=rotr(w[i-15],7)^rotr(w[i-15],18)^(w[i-15]>>3); const auto s1=rotr(w[i-2],17)^rotr(w[i-2],19)^(w[i-2]>>10); w[i]=w[i-16]+s0+w[i-7]+s1; }
        std::uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i=0;i<64;++i) { const auto s1=rotr(e,6)^rotr(e,11)^rotr(e,25); const auto ch=(e&f)^((~e)&g); const auto t1=hh+s1+ch+k[i]+w[i]; const auto s0=rotr(a,2)^rotr(a,13)^rotr(a,22); const auto maj=(a&b)^(a&c)^(b&c); const auto t2=s0+maj; hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2; }
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
    }
    static constexpr char hex[]="0123456789abcdef";
    std::string out; out.reserve(64);
    for (auto word:h) for (int shift=28;shift>=0;shift-=4) out.push_back(hex[(word>>shift)&0x0fU]);
    return out;
}

}  // namespace xui
