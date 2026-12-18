#include "kestrel/data/ibkr_protocol.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace kestrel::data::ibkr {
namespace {

std::string Bytes(std::initializer_list<unsigned> values) {
    std::string out;
    for (auto v : values) {
        out.push_back(static_cast<char>(v));
    }
    return out;
}

TEST(IbkrProtoWriter, WritesScalarsInTheProtobufWireFormat) {
    ProtoWriter w;
    w.Int32(1, 150);         // tag 0x08, varint 150 = 0x96 0x01
    w.String(2, "ab");       // tag 0x12, length 2
    w.Bool(3, true);         // tag 0x18
    w.Double(4, 1.0);        // tag 0x21, little-endian 0x3FF0...
    EXPECT_EQ(w.Bytes(), Bytes({0x08, 0x96, 0x01, 0x12, 0x02, 'a', 'b', 0x18,
                                0x01, 0x21, 0, 0, 0, 0, 0, 0, 0xF0, 0x3F}));
}

TEST(IbkrProtoWriter, SignExtendsANegativeInt32ToTenBytes) {
    ProtoWriter w;
    w.Int32(1, -1);
    EXPECT_EQ(w.Bytes(), Bytes({0x08, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                0xFF, 0xFF, 0x01}));
    ProtoReader reader(w.Bytes());
    auto field = reader.Next();
    ASSERT_TRUE(field && *field);
    EXPECT_EQ((*field)->AsInt32().value(), -1);
}

TEST(IbkrProtoReader, ReadsEveryWireTypeAndEnds) {
    ProtoWriter w;
    w.Int64(1, 1'765'000'000'123);
    w.Double(2, -21345.25);
    w.String(3, "NQ");
    ProtoReader reader(w.Bytes());
    auto a = reader.Next();
    ASSERT_TRUE(a && *a);
    EXPECT_EQ((*a)->AsInt64().value(), 1'765'000'000'123);
    auto b = reader.Next();
    ASSERT_TRUE(b && *b);
    EXPECT_DOUBLE_EQ((*b)->AsDouble().value(), -21345.25);
    auto c = reader.Next();
    ASSERT_TRUE(c && *c);
    EXPECT_EQ((*c)->AsString().value(), "NQ");
    auto end = reader.Next();
    ASSERT_TRUE(end);
    EXPECT_FALSE(*end);
}

TEST(IbkrProtoReader, RejectsTruncatedAndMistypedFields) {
    const std::string truncated_bytes = Bytes({0x12, 0x05, 'a'});
    ProtoReader truncated(truncated_bytes);
    EXPECT_FALSE(truncated.Next());

    const std::string unterminated_bytes = Bytes({0x08, 0x80});
    ProtoReader unterminated(unterminated_bytes);
    EXPECT_FALSE(unterminated.Next());

    ProtoWriter w;
    w.String(1, "x");
    ProtoReader mistyped(w.Bytes());
    auto field = mistyped.Next();
    ASSERT_TRUE(field && *field);
    EXPECT_FALSE((*field)->AsInt32());
}

TEST(IbkrFraming, HandshakeRequestIsApiThenTheLengthPrefixedRange) {
    const auto bytes = HandshakeRequest(226, 228);
    EXPECT_EQ(bytes, std::string("API\0", 4) + Bytes({0, 0, 0, 9}) +
                         "v226..228");
}

TEST(IbkrFraming, ParsesTheHandshakeReply) {
    auto reply = ParseHandshakeReply(std::string("228\0" "20261218 09:30:00 EST\0",
                                                 26));
    ASSERT_TRUE(reply) << reply.error().ToString();
    EXPECT_EQ(reply->server_version, 228);
    EXPECT_EQ(reply->connection_time, "20261218 09:30:00 EST");
    EXPECT_FALSE(ParseHandshakeReply("garbage"));
    EXPECT_FALSE(ParseHandshakeReply(std::string("x\0y\0", 4)));
}

TEST(IbkrFraming, FramesAProtobufMessageWithItsIdPlus200) {
    const auto frame = FrameProtobuf(out::kStartApi, "ab");
    EXPECT_EQ(frame, Bytes({0, 0, 0, 6, 0, 0, 1, 15}) + "ab");  // 71 + 200
    FrameReader reader;
    reader.Append(frame);
    auto body = reader.Next();
    ASSERT_TRUE(body && *body);
    auto message = SplitMessage(**body);
    ASSERT_TRUE(message);
    EXPECT_TRUE(message->protobuf);
    EXPECT_EQ(message->id, out::kStartApi);
    EXPECT_EQ(message->payload, "ab");
}

TEST(IbkrFraming, FrameReaderWaitsForWholeFramesAcrossChunks) {
    const auto frames =
        FrameProtobuf(in::kNextValidId, reply::NextValidId(7)) +
        FrameProtobuf(in::kManagedAccounts, reply::ManagedAccounts("DU1"));
    FrameReader reader;
    std::vector<std::string> bodies;
    for (char c : frames) {  // one byte at a time
        reader.Append(std::string_view(&c, 1));
        while (true) {
            auto body = reader.Next();
            ASSERT_TRUE(body);
            if (!*body) {
                break;
            }
            bodies.push_back(**body);
        }
    }
    ASSERT_EQ(bodies.size(), 2U);
    auto first = SplitMessage(bodies[0]);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->id, in::kNextValidId);
    EXPECT_EQ(DecodeNextValidId(first->payload).value(), 7);
    auto second = SplitMessage(bodies[1]);
    ASSERT_TRUE(second);
    EXPECT_EQ(DecodeManagedAccounts(second->payload).value(), "DU1");
}

TEST(IbkrFraming, RejectsAnOversizedFrameAndTellsTextFramesApart) {
    FrameReader reader;
    reader.Append(Bytes({0x7F, 0xFF, 0xFF, 0xFF}));
    EXPECT_FALSE(reader.Next());

    auto text = SplitMessage(Bytes({0, 0, 0, 47}) + std::string("1\0", 2));
    ASSERT_TRUE(text);
    EXPECT_FALSE(text->protobuf);
    EXPECT_EQ(text->id, 47);
}

TEST(IbkrMessages, HistoricalDataRequestRoundTrips) {
    HistoricalDataRequest r;
    r.req_id = 12;
    r.contract.con_id = 620731015;
    r.contract.exchange = "CME";
    r.end_date_time = "20261218-21:00:00";
    r.bar_size = "5 mins";
    r.duration = "2 D";
    r.use_rth = false;
    r.keep_up_to_date = true;
    auto decoded =
        request::HistoricalDataRequest(EncodeHistoricalDataRequest(r));
    ASSERT_TRUE(decoded) << decoded.error().ToString();
    EXPECT_EQ(decoded->req_id, 12);
    EXPECT_EQ(decoded->contract, r.contract);
    EXPECT_EQ(decoded->end_date_time, r.end_date_time);
    EXPECT_EQ(decoded->bar_size, "5 mins");
    EXPECT_EQ(decoded->duration, "2 D");
    EXPECT_FALSE(decoded->use_rth);
    EXPECT_EQ(decoded->what_to_show, "TRADES");
    EXPECT_EQ(decoded->format_date, 2);
    EXPECT_TRUE(decoded->keep_up_to_date);
}

TEST(IbkrMessages, ContractDataRoundTripsWithItsDetails) {
    ContractData data;
    data.req_id = 3;
    data.contract = {.con_id = 1,
                     .symbol = "NQ",
                     .sec_type = "FUT",
                     .last_trade_date_or_contract_month = "20270319",
                     .multiplier = 20,
                     .exchange = "CME",
                     .currency = "USD",
                     .local_symbol = "NQH7",
                     .trading_class = "NQ",
                     .include_expired = false,
                     .last_trade_date = "20270319"};
    data.details.min_tick = "0.25";
    data.details.time_zone_id = "US/Central";
    data.details.real_expiration_date = "20270319";
    auto decoded = DecodeContractData(reply::ContractData(data));
    ASSERT_TRUE(decoded) << decoded.error().ToString();
    EXPECT_EQ(decoded->req_id, 3);
    EXPECT_EQ(decoded->contract, data.contract);
    EXPECT_EQ(decoded->details, data.details);

    auto request = request::ContractDataRequest(
        EncodeContractDataRequest(4, data.contract));
    ASSERT_TRUE(request);
    EXPECT_EQ(request->req_id, 4);
    EXPECT_EQ(request->contract, data.contract);
}

TEST(IbkrMessages, HistoricalBarsAndUpdatesRoundTrip) {
    HistoricalData data{.req_id = 5,
                        .bars = {{"1766068200", 1.5, 2.25, 1.25, 2, "10",
                                  "1.8", 4},
                                 {"1766068500", 2, 2, 2, 2, "0", "2", 0}}};
    auto decoded = DecodeHistoricalData(reply::HistoricalData(data));
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->req_id, 5);
    EXPECT_EQ(decoded->bars, data.bars);

    HistoricalDataUpdate update{.req_id = 5, .bar = data.bars[1]};
    auto u = DecodeHistoricalDataUpdate(reply::HistoricalDataUpdate(update));
    ASSERT_TRUE(u);
    EXPECT_EQ(u->bar, update.bar);
}

TEST(IbkrMessages, ErrorsTicksAndTimeDecode) {
    auto error = DecodeErrorMessage(reply::ErrorMessage(
        {.id = 9, .time_ms = 1, .code = 162, .message = "pacing"}));
    ASSERT_TRUE(error);
    EXPECT_EQ(error->id, 9);
    EXPECT_EQ(error->code, 162);
    EXPECT_EQ(error->message, "pacing");

    auto price = DecodeTickPrice(reply::TickPrice(
        {.req_id = 2, .tick_type = tick::kBid, .price = 21000.5, .size = "3"}));
    ASSERT_TRUE(price);
    EXPECT_EQ(price->tick_type, tick::kBid);
    EXPECT_DOUBLE_EQ(price->price, 21000.5);
    EXPECT_EQ(price->size, "3");

    auto size = DecodeTickSize(
        reply::TickSize({.req_id = 2, .tick_type = tick::kAskSize, .size = "7"}));
    ASSERT_TRUE(size);
    EXPECT_EQ(size->size, "7");

    auto str = DecodeTickString(reply::TickString(
        {.req_id = 2, .tick_type = tick::kLastTimestamp, .value = "1766068200"}));
    ASSERT_TRUE(str);
    EXPECT_EQ(str->value, "1766068200");

    EXPECT_EQ(DecodeCurrentTime(reply::CurrentTime(1766068200)).value(),
              1766068200);
    EXPECT_EQ(request::StartApiClientId(EncodeStartApi(17)).value(), 17);
    EXPECT_EQ(request::MarketDataType(
                  EncodeMarketDataTypeRequest(MarketDataType::kDelayed))
                  .value(),
              3);
}

TEST(IbkrMessages, AnEmptyGenericTickListIsLeftOut) {
    // The gateway rejects a present but empty list (error 321).
    const auto fields = [](const std::string& bytes) {
        std::vector<int> numbers;
        ProtoReader reader(bytes);
        while (auto field = reader.Next().value()) {
            numbers.push_back(field->number);
        }
        return numbers;
    };
    MarketDataRequest r;
    r.req_id = 4;
    r.contract.con_id = 202603;
    EXPECT_EQ(fields(EncodeMarketDataRequest(r)),
              (std::vector<int>{1, 2, 4, 5}));
    r.generic_ticks = "233";
    EXPECT_EQ(fields(EncodeMarketDataRequest(r)),
              (std::vector<int>{1, 2, 3, 4, 5}));
}

TEST(IbkrMessages, AHistoryRequestLeavesOutAnEmptyEndTime) {
    // A bar stream (keep up to date) must give no end time at all.
    HistoricalDataRequest r;
    r.req_id = 5;
    r.contract.con_id = 202603;
    r.bar_size = "5 mins";
    r.duration = "1 D";
    r.keep_up_to_date = true;
    std::vector<int> numbers;
    const auto bytes = EncodeHistoricalDataRequest(r);
    ProtoReader reader(bytes);
    while (auto field = reader.Next().value()) {
        numbers.push_back(field->number);
    }
    EXPECT_EQ(numbers, (std::vector<int>{1, 2, 4, 5, 6, 7, 8, 9}));
}

TEST(IbkrMessages, UnknownFieldsAreSkipped) {
    ProtoWriter w;
    w.Int32(1, 8);
    w.String(99, "future field");
    w.Int32(3, 200);
    auto error = DecodeErrorMessage(w.Bytes());
    ASSERT_TRUE(error);
    EXPECT_EQ(error->id, 8);
    EXPECT_EQ(error->code, 200);
}

}  // namespace
}  // namespace kestrel::data::ibkr
