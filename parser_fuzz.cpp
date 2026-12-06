#include "authentication.hpp"
#include "custom_packets.hpp"
#include "pacing.hpp"
#include "replication.hpp"
#include <apexnet/serialization.hpp>

#ifndef APEXNET_LIBFUZZER
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#endif

namespace {
struct Record {
    std::uint32_t index = 0;
    std::vector<std::string> labels;
    std::optional<std::int32_t> value;
};
template<class Archive> void apexnet_fields(Archive& fields, Record& record) {
    fields(record.index, record.labels, record.value);
}
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t length) {
    using namespace apexnet;
    if (length > 65536)
        return 0;
    Bytes bytes;
    if (length)
        bytes.assign(data, data + length);
    decode_control(bytes);
    decode_inputs(bytes);
    decode_snapshot(bytes);
    decode_datagram(bytes);
    decode_batch(bytes, 1);
    decode_world(bytes, nullptr);
    decode_event(bytes);
    decode_rpc(bytes);
    decode_custom(bytes);
    auth_header(bytes, 'B');
    serialization::decode<Record>(bytes);
    return 0;
}

#ifndef APEXNET_LIBFUZZER
int main(int argc, char** argv) {
    using namespace apexnet;
    Link link;
    PacketPacer pacer;
    std::vector<Bytes> seeds{
        encode(Control{ControlKind::hello, 123}),
        encode_inputs({{1, 2}, {2, 4}}),
        encode(Snapshot{8, 1, {{1, 500, 600}}, 100}),
        encode_world({8, 1, 100, {{1, {1, 1, 1, 400000, 300000, {{4, 17}}}}}}),
        encode_rpc({8, 1, 1, {5, 6}}),
        encode_event({2, 1, {42}}),
        encode_custom(18, {11, 22}),
        make_query(7, "test"),
        *serialization::encode(Record{7, {"alpha", "beta"}, -10})
    };
    link.queue(6, seeds[4]);
    pacer.flush(Link::Clock::now(), link, 1, [&](const Bytes& batch) { seeds.push_back(batch); });
    if (argc == 2) {
        const std::filesystem::path directory(argv[1]);
        std::filesystem::create_directories(directory);
        for (std::size_t i = 0; i < seeds.size(); ++i) {
            std::ofstream file(directory / ("seed-" + std::to_string(i)), std::ios::binary);
            file.write(reinterpret_cast<const char*>(seeds[i].data()), seeds[i].size());
            if (!file)
                return 1;
        }
    }
    std::mt19937 random(38161);
    for (unsigned i = 0; i < 12000; ++i) {
        Bytes input = seeds[i % seeds.size()];
        if (i % 4 == 0)
            input.resize(random() % 1400);
        if (i % 4 == 1)
            input.resize(random() % (input.size() + 1));
        for (unsigned changes = 0; changes < 1 + i % 7 && !input.empty(); ++changes)
            input[random() % input.size()] ^= static_cast<std::uint8_t>(random());
        LLVMFuzzerTestOneInput(input.data(), input.size());
    }
    std::cout << "12,000 seeded parser mutations completed\n";
}
#endif
