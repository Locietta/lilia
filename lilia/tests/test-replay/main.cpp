#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <glaze/json.hpp>

#include <lilia/onebot/message.h>
#include <lilia/replay.h>
#include <lilia/store/store.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {

using namespace lilia;
using lilia::test::require;

constexpr i64 k_self = 10001;
constexpr i64 k_group = 555;

store::StoredMessage line(i64 row, i64 time, i64 sender, std::string name, std::string text, bool self = false) {
    return {.chat = {.type = "group", .id = k_group},
            .message_id = row * 10,
            .sender_id = self ? k_self : sender,
            .sender_name = std::move(name),
            .time = time,
            .segments_json = R"([{"type":"text","data":{"text":")" + text + R"("}}])",
            .text = text,
            .from_self = self,
            .row_id = row};
}

void test_probe_labels() {
    auto source = store::Store::open_memory();
    require(source.has_value(), "open");
    for (const auto &row : {line(1, 300, 2001, "阿明", "在吗"), line(2, 100, 2002, "小红", "早"), line(3, 200, 2001, "阿明", "好")})
        require(source->add_message(row).has_value(), "stored");
    const auto path = std::filesystem::temp_directory_path() / "lilia-test-probe-labels.json";
    std::ofstream(path)
        << R"({"labels": [{"chat_id": 555, "message_id": 10, "to": "her"}, {"chat_id": 555, "message_id": 20, "to": "group"},
        {"chat_id": 555, "message_id": 30, "to": "unclear"}, {"chat_id": 555, "message_id": 99, "to": "other", "note": "x"}]})";
    const auto labels = read_probe_labels(path, *source);
    std::filesystem::remove(path);
    require(labels && labels->size() == 3, "unclear is left out");
    require((*labels)[0].row_id == 0 && (*labels)[1].row_id == 2 && (*labels)[2].row_id == 1 && (*labels)[2].to_her(),
            "in time order, a line not in the copy first with row 0");
    require(!read_probe_labels("missing-labels.json", *source), "a missing file does not read");
}

void test_probe_picks() {
    const auto label = [](i64 row, bool to_her, std::string type = "group") {
        return ProbeLabel{
            .chat = {.type = std::move(type), .id = k_group}, .message_id = row * 10, .row_id = row, .addressee = to_her ? "her" : "other"};
    };
    const std::vector<ProbeLabel> labels{label(1, false), label(2, true), label(3, false), label(4, false), label(5, false, "private"),
                                         label(6, true)};
    const auto rows = [](const std::vector<ProbeLabel> &picked) {
        std::vector<i64> out;
        for (const auto &one : picked) out.push_back(one.row_id);
        return out;
    };
    require(rows(pick_probe_labels(labels, 0)) == std::vector<i64>{1, 2, 3, 4, 6}, "no limit: every group line");
    require(rows(pick_probe_labels(labels, 3)) == std::vector<i64>{2, 4, 6}, "every line to her, then the newest others");
    require(rows(pick_probe_labels(labels, 1)) == std::vector<i64>{2, 6}, "lines to her are never cut");
}

void test_probe_flow() {
    auto source = store::Store::open_memory();
    require(source.has_value(), "open");
    const auto with = [](store::StoredMessage row, const onebot::Message &segments) {
        row.segments_json = glz::write_json(segments).value_or("[]");
        return row;
    };
    auto notice = line(5, 150, 0, "群通知", "小明戳了戳莉莉娅");
    notice.segments_json = "[]";
    const std::vector<store::StoredMessage> rows{
        with(line(1, 100, 2001, "阿明", "在吗"), {onebot::at_segment(k_self), onebot::text_segment(" 在吗")}),
        line(2, 110, 0, "莉莉娅", "在", true),
        line(3, 120, 2002, "小红", "早"),
        with(line(4, 130, 2001, "阿明", "你在干嘛"), {onebot::reply_segment(20), onebot::text_segment("你在干嘛")}),
        notice,
        line(6, 160, 2002, "小红", "莉莉娅也来"),
        line(7, 170, 0, "莉莉娅", "来了", true),
        line(8, 180, 2001, "阿明", "好"),
    };
    for (const auto &row : rows) require(source->add_message(row).has_value(), "stored");
    ChatConfig config;
    config.groups = {k_group};
    config.aliases = {"莉莉娅"};
    const auto flow = probe_flow(rows, k_self, config, *source);
    std::vector<i64> unseen;
    for (const auto &row : flow.unseen) unseen.push_back(row.row_id);
    require(unseen == std::vector<i64>{4, 6, 8}, "the last three of others' lines are new; notices and hers are not");
    require(flow.addressed == 40, "a quote of her line addresses her; the older @ is not new");
    require(flow.named == 60, "her name");
    require(self_id_of(*source, {k_group}) == k_self, "her id from her lines");
}

} // namespace

int main() {
    try {
        test_probe_labels();
        test_probe_picks();
        test_probe_flow();
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}