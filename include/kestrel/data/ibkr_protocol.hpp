#pragma once

// The wire protocol of Interactive Brokers' TWS / IB Gateway API (server
// versions 226 and later, which every gateway IBKR accepts from December 2026
// speaks): pure encoding and decoding, no I/O.
//
// The connection opens with a text handshake: the client sends "API\0", then a
// length-prefixed "v<min>..<max>"; the gateway answers with a length-prefixed
// "<server version>\0<connection time>\0". From then on every message, both
// ways, is a 4-byte big-endian length, a 4-byte big-endian message id, and the
// body. An id above 200 marks a Protocol Buffers body whose message id is the
// wire id less 200; the bodies are written and read here with a minimal
// Protocol Buffers codec, for the few messages Kestrel uses. Kestrel's own
// code: the field numbers and message ids are the protocol's, and nothing is
// generated from IBKR's schema files.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/types/error.hpp"

namespace kestrel::data::ibkr {

// --- Protocol Buffers ------------------------------------------------------

// Writes one message's fields in the order they are added. Every setter
// writes its field, default value or not: the protocol's fields are proto3
// "optional", so a field that was written is distinct from one left out.
class ProtoWriter {
   public:
    void Int32(int field, std::int32_t value);
    void Int64(int field, std::int64_t value);
    void Bool(int field, bool value);
    void Double(int field, double value);
    void String(int field, std::string_view value);
    // An embedded message, or one entry of a map<string, string>.
    void Message(int field, const ProtoWriter& message);
    void MapEntry(int field, std::string_view key, std::string_view value);

    const std::string& Bytes() const { return mBytes; }

   private:
    void Tag(int field, int wire_type);
    void Varint(std::uint64_t value);
    std::string mBytes;
};

// Reads a message's fields one at a time, in wire order.
class ProtoReader {
   public:
    enum class WireType : std::uint8_t {
        kVarint = 0,
        kFixed64 = 1,
        kBytes = 2,
        kFixed32 = 5,
    };
    struct Field {
        int number = 0;
        WireType type = WireType::kVarint;
        std::uint64_t scalar = 0;  // varint or fixed value
        std::string_view bytes;    // kBytes: the field's contents

        // The field as each protobuf type; a field of the wrong wire type is
        // an error.
        types::Result<std::int32_t> AsInt32() const;
        types::Result<std::int64_t> AsInt64() const;
        types::Result<bool> AsBool() const;
        types::Result<double> AsDouble() const;
        types::Result<std::string> AsString() const;
    };

    explicit ProtoReader(std::string_view bytes) : mRest(bytes) {}
    // The reader keeps a view of the bytes: not over a temporary string.
    explicit ProtoReader(std::string&& bytes) = delete;

    // The next field, nullopt at the end of the message, or an error for a
    // malformed or truncated message.
    types::Result<std::optional<Field>> Next();

   private:
    types::Result<std::uint64_t> ReadVarint();
    std::string_view mRest;
};

// --- Framing -----------------------------------------------------------------

// The protocol versions Kestrel speaks: 226 (TWS API 10.51) is the oldest
// every accepted gateway serves; 228 is the newest Kestrel knows.
inline constexpr int kMinServerVersion = 226;
inline constexpr int kMaxServerVersion = 228;

// A body with a wire id above this is Protocol Buffers.
inline constexpr std::uint32_t kProtobufIdOffset = 200;

// The longest frame accepted from the gateway; a longer length is taken as a
// corrupt stream.
inline constexpr std::uint32_t kMaxFrameBytes = 64U * 1024U * 1024U;

// The client's opening bytes: "API\0" and the length-prefixed version range.
std::string HandshakeRequest(int min_version = kMinServerVersion,
                             int max_version = kMaxServerVersion);

// The gateway's answer to the handshake (a frame's body).
struct HandshakeReply {
    int server_version = 0;
    std::string connection_time;
};
types::Result<HandshakeReply> ParseHandshakeReply(std::string_view body);

// A Protocol Buffers message framed for the wire: length, id + 200, body.
std::string FrameProtobuf(int message_id, std::string_view body);

// Splits received bytes into frame bodies.
class FrameReader {
   public:
    void Append(std::string_view bytes);
    // The next complete frame's body (without its length), nullopt until one
    // has fully arrived, or an error when a length exceeds kMaxFrameBytes.
    types::Result<std::optional<std::string>> Next();

   private:
    std::string mBuffer;
    std::size_t mOffset = 0;
};

// A post-handshake frame body: its message id and payload. Text frames (ids
// up to 200; at these server versions only tickEFP, which Kestrel does not
// request) come back with `protobuf` false.
struct Message {
    int id = 0;
    bool protobuf = false;
    std::string_view payload;
};
types::Result<Message> SplitMessage(std::string_view body);

// --- Messages ----------------------------------------------------------------

// Message ids the client sends.
namespace out {
inline constexpr int kRequestMarketData = 1;
inline constexpr int kCancelMarketData = 2;
inline constexpr int kRequestContractData = 9;
inline constexpr int kRequestHistoricalData = 20;
inline constexpr int kCancelHistoricalData = 25;
inline constexpr int kRequestCurrentTime = 49;
inline constexpr int kRequestMarketDataType = 59;
inline constexpr int kStartApi = 71;
}  // namespace out

// Message ids the gateway sends.
namespace in {
inline constexpr int kTickPrice = 1;
inline constexpr int kTickSize = 2;
inline constexpr int kErrorMessage = 4;
inline constexpr int kNextValidId = 9;
inline constexpr int kContractData = 10;
inline constexpr int kManagedAccounts = 15;
inline constexpr int kHistoricalData = 17;
inline constexpr int kTickString = 46;
inline constexpr int kCurrentTime = 49;
inline constexpr int kContractDataEnd = 52;
inline constexpr int kMarketDataType = 58;
inline constexpr int kTickReqParams = 81;
inline constexpr int kHistoricalDataUpdate = 90;
inline constexpr int kHistoricalDataEnd = 108;
}  // namespace in

// Market data types (requested with kRequestMarketDataType).
enum class MarketDataType : std::int32_t {
    kLive = 1,
    kFrozen = 2,
    kDelayed = 3,
    kDelayedFrozen = 4,
};

// Tick types of kTickPrice / kTickSize: live, and their delayed equivalents.
namespace tick {
inline constexpr int kBidSize = 0;
inline constexpr int kBid = 1;
inline constexpr int kAsk = 2;
inline constexpr int kAskSize = 3;
inline constexpr int kLast = 4;
inline constexpr int kLastSize = 5;
inline constexpr int kLastTimestamp = 45;  // kTickString: epoch seconds
inline constexpr int kDelayedBid = 66;
inline constexpr int kDelayedAsk = 67;
inline constexpr int kDelayedLast = 68;
inline constexpr int kDelayedBidSize = 69;
inline constexpr int kDelayedAskSize = 70;
inline constexpr int kDelayedLastSize = 71;
inline constexpr int kDelayedLastTimestamp = 88;
}  // namespace tick

// The parts of IBKR's contract Kestrel reads and writes. Strings left empty
// and numbers left at zero are not sent.
struct Contract {
    std::int32_t con_id = 0;
    std::string symbol;
    std::string sec_type;  // "FUT", "STK", ...
    std::string last_trade_date_or_contract_month;  // "YYYYMM" or "YYYYMMDD"
    double multiplier = 0;
    std::string exchange;
    std::string currency;
    std::string local_symbol;
    std::string trading_class;
    bool include_expired = false;
    std::string last_trade_date;  // "YYYYMMDD", in replies

    bool operator==(const Contract&) const = default;
};

struct ContractDetails {
    std::string market_name;
    std::string min_tick;  // decimal text, e.g. "0.25"
    std::string long_name;
    std::string contract_month;
    std::string time_zone_id;
    std::string trading_hours;
    std::string liquid_hours;
    std::string real_expiration_date;  // "YYYYMMDD"
    std::string min_size;
    std::string size_increment;

    bool operator==(const ContractDetails&) const = default;
};

struct ContractData {
    std::int32_t req_id = 0;
    Contract contract;
    ContractDetails details;
};

// One bar as the gateway sends it. With format_date 2 (as Kestrel asks) an
// intraday bar's `date` is its start in epoch seconds.
struct HistoricalBar {
    std::string date;
    double open = 0;
    double high = 0;
    double low = 0;
    double close = 0;
    std::string volume;  // decimal text
    std::string wap;
    std::int32_t bar_count = 0;

    bool operator==(const HistoricalBar&) const = default;
};

struct HistoricalDataRequest {
    std::int32_t req_id = 0;
    Contract contract;
    std::string end_date_time;  // "YYYYMMDD-hh:mm:ss" (UTC), or "" for now
    std::string bar_size;       // "5 mins", ...
    std::string duration;       // "2 D", "3600 S", ...
    bool use_rth = true;
    std::string what_to_show = "TRADES";
    std::int32_t format_date = 2;
    bool keep_up_to_date = false;
};

struct MarketDataRequest {
    std::int32_t req_id = 0;
    Contract contract;
    std::string generic_ticks;
    bool snapshot = false;
};

struct ErrorMessage {
    std::int32_t id = -1;  // the request's id, or -1 for the connection
    std::int64_t time_ms = 0;
    std::int32_t code = 0;
    std::string message;
};

struct TickPrice {
    std::int32_t req_id = 0;
    std::int32_t tick_type = 0;
    double price = 0;
    std::string size;
};

struct TickSize {
    std::int32_t req_id = 0;
    std::int32_t tick_type = 0;
    std::string size;
};

struct TickString {
    std::int32_t req_id = 0;
    std::int32_t tick_type = 0;
    std::string value;
};

struct HistoricalData {
    std::int32_t req_id = 0;
    std::vector<HistoricalBar> bars;
};

struct HistoricalDataUpdate {
    std::int32_t req_id = 0;
    HistoricalBar bar;
};

// Request bodies (Protocol Buffers, unframed).
std::string EncodeStartApi(std::int32_t client_id,
                           std::string_view optional_capabilities = {});
std::string EncodeContractDataRequest(std::int32_t req_id,
                                      const Contract& contract);
std::string EncodeHistoricalDataRequest(const HistoricalDataRequest& request);
std::string EncodeCancelHistoricalData(std::int32_t req_id);
std::string EncodeMarketDataRequest(const MarketDataRequest& request);
std::string EncodeCancelMarketData(std::int32_t req_id);
std::string EncodeMarketDataTypeRequest(MarketDataType type);
std::string EncodeCurrentTimeRequest();

// Reply bodies.
types::Result<ErrorMessage> DecodeErrorMessage(std::string_view body);
types::Result<std::int32_t> DecodeNextValidId(std::string_view body);
types::Result<std::string> DecodeManagedAccounts(std::string_view body);
types::Result<ContractData> DecodeContractData(std::string_view body);
types::Result<std::int32_t> DecodeReqIdOnly(std::string_view body);  // *End
types::Result<HistoricalData> DecodeHistoricalData(std::string_view body);
types::Result<HistoricalDataUpdate> DecodeHistoricalDataUpdate(
    std::string_view body);
types::Result<std::int64_t> DecodeCurrentTime(std::string_view body);
types::Result<TickPrice> DecodeTickPrice(std::string_view body);
types::Result<TickSize> DecodeTickSize(std::string_view body);
types::Result<TickString> DecodeTickString(std::string_view body);

// The same messages encoded as the gateway sends them, for tests and fake
// gateways.
namespace reply {
std::string ErrorMessage(const ibkr::ErrorMessage& error);
std::string NextValidId(std::int32_t order_id);
std::string ManagedAccounts(std::string_view accounts);
std::string ContractData(const ibkr::ContractData& data);
std::string ReqIdOnly(std::int32_t req_id);
std::string HistoricalData(const ibkr::HistoricalData& data);
std::string HistoricalDataUpdate(const ibkr::HistoricalDataUpdate& update);
std::string CurrentTime(std::int64_t seconds);
std::string TickPrice(const ibkr::TickPrice& tick);
std::string TickSize(const ibkr::TickSize& tick);
std::string TickString(const ibkr::TickString& tick);
}  // namespace reply

// Decoders for the request bodies, for fake gateways in tests.
namespace request {
types::Result<std::int32_t> StartApiClientId(std::string_view body);
types::Result<ibkr::ContractData> ContractDataRequest(std::string_view body);
types::Result<ibkr::HistoricalDataRequest> HistoricalDataRequest(
    std::string_view body);
types::Result<ibkr::MarketDataRequest> MarketDataRequest(
    std::string_view body);
types::Result<std::int32_t> MarketDataType(std::string_view body);
}  // namespace request

}  // namespace kestrel::data::ibkr
