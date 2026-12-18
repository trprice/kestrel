#include "kestrel/data/ibkr_protocol.hpp"

#include <bit>
#include <charconv>
#include <limits>

namespace kestrel::data::ibkr {

using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

constexpr int kVarintType = 0;
constexpr int kFixed64Type = 1;
constexpr int kBytesType = 2;

// Protocol Buffers varints are at most 10 bytes (64 bits, 7 per byte).
constexpr int kMaxVarintBytes = 10;

void AppendBigEndian32(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>((value >> 24U) & 0xFFU));
    out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<char>(value & 0xFFU));
}

std::uint32_t ReadBigEndian32(std::string_view bytes) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value = (value << 8U) | static_cast<unsigned char>(bytes[i]);
    }
    return value;
}

std::unexpected<types::Error> Malformed(std::string_view what) {
    return MakeError(ErrorCategory::kParse,
                     "IBKR: malformed message (" + std::string(what) + ")");
}

}  // namespace

// --- ProtoWriter ---------------------------------------------------------

void ProtoWriter::Varint(std::uint64_t value) {
    while (value >= 0x80U) {
        mBytes.push_back(static_cast<char>((value & 0x7FU) | 0x80U));
        value >>= 7U;
    }
    mBytes.push_back(static_cast<char>(value));
}

void ProtoWriter::Tag(int field, int wire_type) {
    Varint((static_cast<std::uint64_t>(field) << 3U) |
           static_cast<std::uint64_t>(wire_type));
}

void ProtoWriter::Int32(int field, std::int32_t value) {
    // A negative int32 is sign-extended to 64 bits, as protobuf does.
    Tag(field, kVarintType);
    Varint(static_cast<std::uint64_t>(static_cast<std::int64_t>(value)));
}

void ProtoWriter::Int64(int field, std::int64_t value) {
    Tag(field, kVarintType);
    Varint(static_cast<std::uint64_t>(value));
}

void ProtoWriter::Bool(int field, bool value) {
    Tag(field, kVarintType);
    Varint(value ? 1U : 0U);
}

void ProtoWriter::Double(int field, double value) {
    Tag(field, kFixed64Type);
    auto bits = std::bit_cast<std::uint64_t>(value);
    for (int i = 0; i < 8; ++i) {
        mBytes.push_back(static_cast<char>(bits & 0xFFU));
        bits >>= 8U;
    }
}

void ProtoWriter::String(int field, std::string_view value) {
    Tag(field, kBytesType);
    Varint(value.size());
    mBytes.append(value);
}

void ProtoWriter::Message(int field, const ProtoWriter& message) {
    String(field, message.Bytes());
}

void ProtoWriter::MapEntry(int field, std::string_view key,
                           std::string_view value) {
    ProtoWriter entry;
    entry.String(1, key);
    entry.String(2, value);
    Message(field, entry);
}

// --- ProtoReader ---------------------------------------------------------

Result<std::uint64_t> ProtoReader::ReadVarint() {
    std::uint64_t value = 0;
    for (int i = 0; i < kMaxVarintBytes; ++i) {
        if (mRest.empty()) {
            return Malformed("truncated varint");
        }
        const auto byte = static_cast<unsigned char>(mRest.front());
        mRest.remove_prefix(1);
        value |= static_cast<std::uint64_t>(byte & 0x7FU) << (7U * i);
        if ((byte & 0x80U) == 0) {
            return value;
        }
    }
    return Malformed("varint longer than 10 bytes");
}

Result<std::optional<ProtoReader::Field>> ProtoReader::Next() {
    if (mRest.empty()) {
        return std::nullopt;
    }
    auto tag = ReadVarint();
    if (!tag) {
        return std::unexpected(tag.error());
    }
    Field field;
    const auto number = *tag >> 3U;
    if (number == 0 || number > std::numeric_limits<std::int32_t>::max()) {
        return Malformed("bad field number");
    }
    field.number = static_cast<int>(number);
    switch (*tag & 0x7U) {
        case kVarintType: {
            field.type = WireType::kVarint;
            auto value = ReadVarint();
            if (!value) {
                return std::unexpected(value.error());
            }
            field.scalar = *value;
            break;
        }
        case kFixed64Type: {
            field.type = WireType::kFixed64;
            if (mRest.size() < 8) {
                return Malformed("truncated fixed64");
            }
            for (int i = 7; i >= 0; --i) {
                field.scalar = (field.scalar << 8U) |
                               static_cast<unsigned char>(mRest[i]);
            }
            mRest.remove_prefix(8);
            break;
        }
        case kBytesType: {
            field.type = WireType::kBytes;
            auto length = ReadVarint();
            if (!length) {
                return std::unexpected(length.error());
            }
            if (*length > mRest.size()) {
                return Malformed("truncated length-delimited field");
            }
            field.bytes = mRest.substr(0, *length);
            mRest.remove_prefix(*length);
            break;
        }
        case 5: {
            field.type = WireType::kFixed32;
            if (mRest.size() < 4) {
                return Malformed("truncated fixed32");
            }
            for (int i = 3; i >= 0; --i) {
                field.scalar = (field.scalar << 8U) |
                               static_cast<unsigned char>(mRest[i]);
            }
            mRest.remove_prefix(4);
            break;
        }
        default:
            return Malformed("unsupported wire type");
    }
    return field;
}

Result<std::int32_t> ProtoReader::Field::AsInt32() const {
    if (type != WireType::kVarint) {
        return Malformed("int32 field is not a varint");
    }
    // An int32 is sent sign-extended; keep the low 32 bits.
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(scalar));
}

Result<std::int64_t> ProtoReader::Field::AsInt64() const {
    if (type != WireType::kVarint) {
        return Malformed("int64 field is not a varint");
    }
    return static_cast<std::int64_t>(scalar);
}

Result<bool> ProtoReader::Field::AsBool() const {
    if (type != WireType::kVarint) {
        return Malformed("bool field is not a varint");
    }
    return scalar != 0;
}

Result<double> ProtoReader::Field::AsDouble() const {
    if (type != WireType::kFixed64) {
        return Malformed("double field is not fixed64");
    }
    return std::bit_cast<double>(scalar);
}

Result<std::string> ProtoReader::Field::AsString() const {
    if (type != WireType::kBytes) {
        return Malformed("string field is not length-delimited");
    }
    return std::string(bytes);
}

// --- Framing ---------------------------------------------------------------

std::string HandshakeRequest(int min_version, int max_version) {
    const std::string range = "v" + std::to_string(min_version) + ".." +
                              std::to_string(max_version);
    std::string out("API\0", 4);
    AppendBigEndian32(out, static_cast<std::uint32_t>(range.size()));
    out += range;
    return out;
}

Result<HandshakeReply> ParseHandshakeReply(std::string_view body) {
    // "<version>\0<time>\0"
    const auto first = body.find('\0');
    if (first == std::string_view::npos) {
        return Malformed("handshake reply has no separator");
    }
    const std::string version_text(body.substr(0, first));
    HandshakeReply reply;
    const char* begin = version_text.c_str();
    const char* end = begin + version_text.size();
    auto [ptr, ec] = std::from_chars(begin, end, reply.server_version);
    if (ec != std::errc() || ptr != end || reply.server_version <= 0) {
        return Malformed("handshake reply has no server version");
    }
    auto rest = body.substr(first + 1);
    if (!rest.empty() && rest.back() == '\0') {
        rest.remove_suffix(1);
    }
    reply.connection_time = std::string(rest);
    return reply;
}

std::string FrameProtobuf(int message_id, std::string_view body) {
    std::string out;
    out.reserve(8 + body.size());
    AppendBigEndian32(out, static_cast<std::uint32_t>(body.size() + 4));
    AppendBigEndian32(out, static_cast<std::uint32_t>(message_id) +
                               kProtobufIdOffset);
    out.append(body);
    return out;
}

void FrameReader::Append(std::string_view bytes) {
    // Drop what has been consumed before growing the buffer.
    if (mOffset > 0 && mOffset >= mBuffer.size() / 2) {
        mBuffer.erase(0, mOffset);
        mOffset = 0;
    }
    mBuffer.append(bytes);
}

Result<std::optional<std::string>> FrameReader::Next() {
    const std::string_view rest =
        std::string_view(mBuffer).substr(mOffset);
    if (rest.size() < 4) {
        return std::nullopt;
    }
    const auto length = ReadBigEndian32(rest);
    if (length > kMaxFrameBytes) {
        return MakeError(ErrorCategory::kParse,
                         "IBKR: frame of " + std::to_string(length) +
                             " bytes is longer than the limit");
    }
    if (rest.size() - 4 < length) {
        return std::nullopt;
    }
    std::string body(rest.substr(4, length));
    mOffset += 4 + length;
    return body;
}

Result<Message> SplitMessage(std::string_view body) {
    if (body.size() < 4) {
        return Malformed("frame shorter than its message id");
    }
    const auto wire_id = ReadBigEndian32(body);
    Message message;
    message.payload = body.substr(4);
    if (wire_id > kProtobufIdOffset) {
        message.protobuf = true;
        message.id = static_cast<int>(wire_id - kProtobufIdOffset);
    } else {
        message.id = static_cast<int>(wire_id);
    }
    return message;
}

// --- Messages ----------------------------------------------------------------

namespace {

// Contract field numbers.
namespace contract_field {
constexpr int kConId = 1;
constexpr int kSymbol = 2;
constexpr int kSecType = 3;
constexpr int kLastTradeDateOrContractMonth = 4;
constexpr int kMultiplier = 7;
constexpr int kExchange = 8;
constexpr int kCurrency = 10;
constexpr int kLocalSymbol = 11;
constexpr int kTradingClass = 12;
constexpr int kIncludeExpired = 18;
constexpr int kLastTradeDate = 21;
}  // namespace contract_field

// ContractDetails field numbers.
namespace details_field {
constexpr int kMarketName = 1;
constexpr int kMinTick = 2;
constexpr int kLongName = 7;
constexpr int kContractMonth = 8;
constexpr int kTimeZoneId = 12;
constexpr int kTradingHours = 13;
constexpr int kLiquidHours = 14;
constexpr int kRealExpirationDate = 22;
constexpr int kMinSize = 24;
constexpr int kSizeIncrement = 25;
}  // namespace details_field

// HistoricalDataBar field numbers.
namespace bar_field {
constexpr int kDate = 1;
constexpr int kOpen = 2;
constexpr int kHigh = 3;
constexpr int kLow = 4;
constexpr int kClose = 5;
constexpr int kVolume = 6;
constexpr int kWap = 7;
constexpr int kBarCount = 8;
}  // namespace bar_field

void WriteIfSet(ProtoWriter& w, int field, const std::string& value) {
    if (!value.empty()) {
        w.String(field, value);
    }
}

ProtoWriter WriteContract(const Contract& c) {
    namespace f = contract_field;
    ProtoWriter w;
    if (c.con_id != 0) {
        w.Int32(f::kConId, c.con_id);
    }
    WriteIfSet(w, f::kSymbol, c.symbol);
    WriteIfSet(w, f::kSecType, c.sec_type);
    WriteIfSet(w, f::kLastTradeDateOrContractMonth,
               c.last_trade_date_or_contract_month);
    if (c.multiplier != 0) {
        w.Double(f::kMultiplier, c.multiplier);
    }
    WriteIfSet(w, f::kExchange, c.exchange);
    WriteIfSet(w, f::kCurrency, c.currency);
    WriteIfSet(w, f::kLocalSymbol, c.local_symbol);
    WriteIfSet(w, f::kTradingClass, c.trading_class);
    if (c.include_expired) {
        w.Bool(f::kIncludeExpired, true);
    }
    WriteIfSet(w, f::kLastTradeDate, c.last_trade_date);
    return w;
}

// Reads each field of `body` into `handle(field)`, which returns an error for
// a field it cannot read. Unknown fields are skipped by the handler.
template <typename Handle>
Result<void> ForEachField(std::string_view body, const Handle& handle) {
    ProtoReader reader(body);
    while (true) {
        auto field = reader.Next();
        if (!field) {
            return std::unexpected(field.error());
        }
        if (!*field) {
            return {};
        }
        if (auto ok = handle(**field); !ok) {
            return ok;
        }
    }
}

// Assigns a decoded value, passing on a decode error.
template <typename T, typename R>
Result<void> Assign(T& target, Result<R> result) {
    if (!result) {
        return std::unexpected(result.error());
    }
    target = std::move(*result);
    return {};
}

Result<Contract> ReadContract(std::string_view body) {
    namespace f = contract_field;
    Contract c;
    auto ok = ForEachField(body, [&](const ProtoReader::Field& field)
                                     -> Result<void> {
        switch (field.number) {
            case f::kConId:
                return Assign(c.con_id, field.AsInt32());
            case f::kSymbol:
                return Assign(c.symbol, field.AsString());
            case f::kSecType:
                return Assign(c.sec_type, field.AsString());
            case f::kLastTradeDateOrContractMonth:
                return Assign(c.last_trade_date_or_contract_month,
                              field.AsString());
            case f::kMultiplier:
                return Assign(c.multiplier, field.AsDouble());
            case f::kExchange:
                return Assign(c.exchange, field.AsString());
            case f::kCurrency:
                return Assign(c.currency, field.AsString());
            case f::kLocalSymbol:
                return Assign(c.local_symbol, field.AsString());
            case f::kTradingClass:
                return Assign(c.trading_class, field.AsString());
            case f::kIncludeExpired:
                return Assign(c.include_expired, field.AsBool());
            case f::kLastTradeDate:
                return Assign(c.last_trade_date, field.AsString());
            default:
                return {};
        }
    });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return c;
}

ProtoWriter WriteDetails(const ContractDetails& d) {
    namespace f = details_field;
    ProtoWriter w;
    WriteIfSet(w, f::kMarketName, d.market_name);
    WriteIfSet(w, f::kMinTick, d.min_tick);
    WriteIfSet(w, f::kLongName, d.long_name);
    WriteIfSet(w, f::kContractMonth, d.contract_month);
    WriteIfSet(w, f::kTimeZoneId, d.time_zone_id);
    WriteIfSet(w, f::kTradingHours, d.trading_hours);
    WriteIfSet(w, f::kLiquidHours, d.liquid_hours);
    WriteIfSet(w, f::kRealExpirationDate, d.real_expiration_date);
    WriteIfSet(w, f::kMinSize, d.min_size);
    WriteIfSet(w, f::kSizeIncrement, d.size_increment);
    return w;
}

Result<ContractDetails> ReadDetails(std::string_view body) {
    namespace f = details_field;
    ContractDetails d;
    auto ok = ForEachField(body, [&](const ProtoReader::Field& field)
                                     -> Result<void> {
        switch (field.number) {
            case f::kMarketName:
                return Assign(d.market_name, field.AsString());
            case f::kMinTick:
                return Assign(d.min_tick, field.AsString());
            case f::kLongName:
                return Assign(d.long_name, field.AsString());
            case f::kContractMonth:
                return Assign(d.contract_month, field.AsString());
            case f::kTimeZoneId:
                return Assign(d.time_zone_id, field.AsString());
            case f::kTradingHours:
                return Assign(d.trading_hours, field.AsString());
            case f::kLiquidHours:
                return Assign(d.liquid_hours, field.AsString());
            case f::kRealExpirationDate:
                return Assign(d.real_expiration_date, field.AsString());
            case f::kMinSize:
                return Assign(d.min_size, field.AsString());
            case f::kSizeIncrement:
                return Assign(d.size_increment, field.AsString());
            default:
                return {};
        }
    });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return d;
}

ProtoWriter WriteBar(const HistoricalBar& b) {
    namespace f = bar_field;
    ProtoWriter w;
    w.String(f::kDate, b.date);
    w.Double(f::kOpen, b.open);
    w.Double(f::kHigh, b.high);
    w.Double(f::kLow, b.low);
    w.Double(f::kClose, b.close);
    w.String(f::kVolume, b.volume);
    w.String(f::kWap, b.wap);
    w.Int32(f::kBarCount, b.bar_count);
    return w;
}

Result<HistoricalBar> ReadBar(std::string_view body) {
    namespace f = bar_field;
    HistoricalBar b;
    auto ok = ForEachField(body, [&](const ProtoReader::Field& field)
                                     -> Result<void> {
        switch (field.number) {
            case f::kDate:
                return Assign(b.date, field.AsString());
            case f::kOpen:
                return Assign(b.open, field.AsDouble());
            case f::kHigh:
                return Assign(b.high, field.AsDouble());
            case f::kLow:
                return Assign(b.low, field.AsDouble());
            case f::kClose:
                return Assign(b.close, field.AsDouble());
            case f::kVolume:
                return Assign(b.volume, field.AsString());
            case f::kWap:
                return Assign(b.wap, field.AsString());
            case f::kBarCount:
                return Assign(b.bar_count, field.AsInt32());
            default:
                return {};
        }
    });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return b;
}

// A message whose fields are (1) req id and then fields 2..n, read by
// `handle` (returning false for a field it does not read).
template <typename T, typename Handle>
Result<T> ReadWithReqId(std::string_view body, const Handle& handle) {
    T value;
    auto ok = ForEachField(body, [&](const ProtoReader::Field& field)
                                     -> Result<void> {
        if (field.number == 1) {
            return Assign(value.req_id, field.AsInt32());
        }
        return handle(value, field);
    });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return value;
}

}  // namespace

std::string EncodeStartApi(std::int32_t client_id,
                           std::string_view optional_capabilities) {
    ProtoWriter w;
    w.Int32(1, client_id);
    if (!optional_capabilities.empty()) {
        w.String(2, optional_capabilities);
    }
    return w.Bytes();
}

std::string EncodeContractDataRequest(std::int32_t req_id,
                                      const Contract& contract) {
    ProtoWriter w;
    w.Int32(1, req_id);
    w.Message(2, WriteContract(contract));
    return w.Bytes();
}

std::string EncodeHistoricalDataRequest(const HistoricalDataRequest& r) {
    ProtoWriter w;
    w.Int32(1, r.req_id);
    w.Message(2, WriteContract(r.contract));
    // Empty strings are left out, not sent as present but empty: a bar
    // stream (keep up to date) must not give an end time at all.
    WriteIfSet(w, 3, r.end_date_time);
    WriteIfSet(w, 4, r.bar_size);
    WriteIfSet(w, 5, r.duration);
    w.Bool(6, r.use_rth);
    WriteIfSet(w, 7, r.what_to_show);
    w.Int32(8, r.format_date);
    w.Bool(9, r.keep_up_to_date);
    return w.Bytes();
}

std::string EncodeCancelHistoricalData(std::int32_t req_id) {
    ProtoWriter w;
    w.Int32(1, req_id);
    return w.Bytes();
}

std::string EncodeMarketDataRequest(const MarketDataRequest& r) {
    ProtoWriter w;
    w.Int32(1, r.req_id);
    w.Message(2, WriteContract(r.contract));
    // Left out when empty: the gateway rejects an empty list (error 321).
    WriteIfSet(w, 3, r.generic_ticks);
    w.Bool(4, r.snapshot);
    w.Bool(5, false);  // regulatory snapshot
    return w.Bytes();
}

std::string EncodeCancelMarketData(std::int32_t req_id) {
    ProtoWriter w;
    w.Int32(1, req_id);
    return w.Bytes();
}

std::string EncodeMarketDataTypeRequest(MarketDataType type) {
    ProtoWriter w;
    w.Int32(1, static_cast<std::int32_t>(type));
    return w.Bytes();
}

std::string EncodeCurrentTimeRequest() { return {}; }

Result<ErrorMessage> DecodeErrorMessage(std::string_view body) {
    ErrorMessage e;
    auto ok = ForEachField(body, [&](const ProtoReader::Field& field)
                                     -> Result<void> {
        switch (field.number) {
            case 1:
                return Assign(e.id, field.AsInt32());
            case 2:
                return Assign(e.time_ms, field.AsInt64());
            case 3:
                return Assign(e.code, field.AsInt32());
            case 4:
                return Assign(e.message, field.AsString());
            default:
                return {};
        }
    });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return e;
}

namespace {

template <typename T, typename Read>
Result<T> SingleField(std::string_view body, int number, T fallback,
                      const Read& read) {
    T value = std::move(fallback);
    auto ok = ForEachField(body, [&](const ProtoReader::Field& field)
                                     -> Result<void> {
        if (field.number == number) {
            return Assign(value, read(field));
        }
        return {};
    });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    return value;
}

}  // namespace

Result<std::int32_t> DecodeNextValidId(std::string_view body) {
    return SingleField<std::int32_t>(
        body, 1, 0, [](const auto& f) { return f.AsInt32(); });
}

Result<std::string> DecodeManagedAccounts(std::string_view body) {
    return SingleField<std::string>(
        body, 1, {}, [](const auto& f) { return f.AsString(); });
}

Result<std::int32_t> DecodeReqIdOnly(std::string_view body) {
    return SingleField<std::int32_t>(
        body, 1, 0, [](const auto& f) { return f.AsInt32(); });
}

Result<std::int64_t> DecodeCurrentTime(std::string_view body) {
    return SingleField<std::int64_t>(
        body, 1, 0, [](const auto& f) { return f.AsInt64(); });
}

Result<ContractData> DecodeContractData(std::string_view body) {
    return ReadWithReqId<ContractData>(
        body,
        [](ContractData& data, const ProtoReader::Field& field)
            -> Result<void> {
            if (field.number == 2) {
                auto bytes = field.AsString();
                if (!bytes) {
                    return std::unexpected(bytes.error());
                }
                return Assign(data.contract, ReadContract(*bytes));
            }
            if (field.number == 3) {
                auto bytes = field.AsString();
                if (!bytes) {
                    return std::unexpected(bytes.error());
                }
                return Assign(data.details, ReadDetails(*bytes));
            }
            return {};
        });
}

Result<HistoricalData> DecodeHistoricalData(std::string_view body) {
    return ReadWithReqId<HistoricalData>(
        body,
        [](HistoricalData& data, const ProtoReader::Field& field)
            -> Result<void> {
            if (field.number != 2) {
                return {};
            }
            auto bytes = field.AsString();
            if (!bytes) {
                return std::unexpected(bytes.error());
            }
            auto bar = ReadBar(*bytes);
            if (!bar) {
                return std::unexpected(bar.error());
            }
            data.bars.push_back(std::move(*bar));
            return {};
        });
}

Result<HistoricalDataUpdate> DecodeHistoricalDataUpdate(
    std::string_view body) {
    return ReadWithReqId<HistoricalDataUpdate>(
        body,
        [](HistoricalDataUpdate& update, const ProtoReader::Field& field)
            -> Result<void> {
            if (field.number != 2) {
                return {};
            }
            auto bytes = field.AsString();
            if (!bytes) {
                return std::unexpected(bytes.error());
            }
            return Assign(update.bar, ReadBar(*bytes));
        });
}

Result<TickPrice> DecodeTickPrice(std::string_view body) {
    return ReadWithReqId<TickPrice>(
        body,
        [](TickPrice& tick, const ProtoReader::Field& field) -> Result<void> {
            switch (field.number) {
                case 2:
                    return Assign(tick.tick_type, field.AsInt32());
                case 3:
                    return Assign(tick.price, field.AsDouble());
                case 4:
                    return Assign(tick.size, field.AsString());
                default:
                    return {};
            }
        });
}

Result<TickSize> DecodeTickSize(std::string_view body) {
    return ReadWithReqId<TickSize>(
        body,
        [](TickSize& tick, const ProtoReader::Field& field) -> Result<void> {
            switch (field.number) {
                case 2:
                    return Assign(tick.tick_type, field.AsInt32());
                case 3:
                    return Assign(tick.size, field.AsString());
                default:
                    return {};
            }
        });
}

Result<TickString> DecodeTickString(std::string_view body) {
    return ReadWithReqId<TickString>(
        body,
        [](TickString& tick, const ProtoReader::Field& field) -> Result<void> {
            switch (field.number) {
                case 2:
                    return Assign(tick.tick_type, field.AsInt32());
                case 3:
                    return Assign(tick.value, field.AsString());
                default:
                    return {};
            }
        });
}

namespace reply {

std::string ErrorMessage(const ibkr::ErrorMessage& error) {
    ProtoWriter w;
    w.Int32(1, error.id);
    w.Int64(2, error.time_ms);
    w.Int32(3, error.code);
    w.String(4, error.message);
    return w.Bytes();
}

std::string NextValidId(std::int32_t order_id) {
    ProtoWriter w;
    w.Int32(1, order_id);
    return w.Bytes();
}

std::string ManagedAccounts(std::string_view accounts) {
    ProtoWriter w;
    w.String(1, accounts);
    return w.Bytes();
}

std::string ContractData(const ibkr::ContractData& data) {
    ProtoWriter w;
    w.Int32(1, data.req_id);
    w.Message(2, WriteContract(data.contract));
    w.Message(3, WriteDetails(data.details));
    return w.Bytes();
}

std::string ReqIdOnly(std::int32_t req_id) {
    ProtoWriter w;
    w.Int32(1, req_id);
    return w.Bytes();
}

std::string HistoricalData(const ibkr::HistoricalData& data) {
    ProtoWriter w;
    w.Int32(1, data.req_id);
    for (const auto& bar : data.bars) {
        w.Message(2, WriteBar(bar));
    }
    return w.Bytes();
}

std::string HistoricalDataUpdate(const ibkr::HistoricalDataUpdate& update) {
    ProtoWriter w;
    w.Int32(1, update.req_id);
    w.Message(2, WriteBar(update.bar));
    return w.Bytes();
}

std::string CurrentTime(std::int64_t seconds) {
    ProtoWriter w;
    w.Int64(1, seconds);
    return w.Bytes();
}

std::string TickPrice(const ibkr::TickPrice& tick) {
    ProtoWriter w;
    w.Int32(1, tick.req_id);
    w.Int32(2, tick.tick_type);
    w.Double(3, tick.price);
    if (!tick.size.empty()) {
        w.String(4, tick.size);
    }
    return w.Bytes();
}

std::string TickSize(const ibkr::TickSize& tick) {
    ProtoWriter w;
    w.Int32(1, tick.req_id);
    w.Int32(2, tick.tick_type);
    w.String(3, tick.size);
    return w.Bytes();
}

std::string TickString(const ibkr::TickString& tick) {
    ProtoWriter w;
    w.Int32(1, tick.req_id);
    w.Int32(2, tick.tick_type);
    w.String(3, tick.value);
    return w.Bytes();
}

}  // namespace reply

namespace request {

Result<std::int32_t> StartApiClientId(std::string_view body) {
    return SingleField<std::int32_t>(
        body, 1, 0, [](const auto& f) { return f.AsInt32(); });
}

Result<ibkr::ContractData> ContractDataRequest(std::string_view body) {
    return ReadWithReqId<ibkr::ContractData>(
        body,
        [](ibkr::ContractData& data, const ProtoReader::Field& field)
            -> Result<void> {
            if (field.number != 2) {
                return {};
            }
            auto bytes = field.AsString();
            if (!bytes) {
                return std::unexpected(bytes.error());
            }
            return Assign(data.contract, ReadContract(*bytes));
        });
}

Result<ibkr::HistoricalDataRequest> HistoricalDataRequest(
    std::string_view body) {
    return ReadWithReqId<ibkr::HistoricalDataRequest>(
        body,
        [](ibkr::HistoricalDataRequest& r, const ProtoReader::Field& field)
            -> Result<void> {
            switch (field.number) {
                case 2: {
                    auto bytes = field.AsString();
                    if (!bytes) {
                        return std::unexpected(bytes.error());
                    }
                    return Assign(r.contract, ReadContract(*bytes));
                }
                case 3:
                    return Assign(r.end_date_time, field.AsString());
                case 4:
                    return Assign(r.bar_size, field.AsString());
                case 5:
                    return Assign(r.duration, field.AsString());
                case 6:
                    return Assign(r.use_rth, field.AsBool());
                case 7:
                    return Assign(r.what_to_show, field.AsString());
                case 8:
                    return Assign(r.format_date, field.AsInt32());
                case 9:
                    return Assign(r.keep_up_to_date, field.AsBool());
                default:
                    return {};
            }
        });
}

Result<ibkr::MarketDataRequest> MarketDataRequest(std::string_view body) {
    return ReadWithReqId<ibkr::MarketDataRequest>(
        body,
        [](ibkr::MarketDataRequest& r, const ProtoReader::Field& field)
            -> Result<void> {
            switch (field.number) {
                case 2: {
                    auto bytes = field.AsString();
                    if (!bytes) {
                        return std::unexpected(bytes.error());
                    }
                    return Assign(r.contract, ReadContract(*bytes));
                }
                case 3:
                    return Assign(r.generic_ticks, field.AsString());
                case 4:
                    return Assign(r.snapshot, field.AsBool());
                default:
                    return {};
            }
        });
}

Result<std::int32_t> MarketDataType(std::string_view body) {
    return SingleField<std::int32_t>(
        body, 1, 0, [](const auto& f) { return f.AsInt32(); });
}

}  // namespace request

}  // namespace kestrel::data::ibkr
