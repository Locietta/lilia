#include <cstdio>
#include <chrono>
#include <format>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <lighter/async/io/loop.h>
#include <lighter/async/runtime/task_group.h>
#include <lighter/async/io/stream.h>
#include <fstream>

#include <lilia/archive/archiver.h>
#include <lilia/net/codec.h>
#include <lilia/onebot/message.h>
#include <lilia/sticker/sticker.h>
#include <lilia/store/store.h>
#include <lilia/tests/support/fake_provider.h>
#include <lilia/tests/support/fake_ws_peer.h>

namespace {

using namespace lilia;
using lilia::test::require;

/// What `scripts/apply_sticker_edits.py` writes for a person's edit.
bool person_edit(store::Store &db, i64 id, std::string_view tags, std::string_view description) {
    auto statement = db.database.prepare("UPDATE stickers SET tags = ?2, description = ?3, modified_by = 'USER' WHERE id = ?1");
    if (statement.has_error()) return false;
    statement->bind(1, id);
    statement->bind(2, tags);
    statement->bind(3, description);
    return statement->run().has_value();
}

void test_snowluma_market_face() {
    // SnowLuma v2.2.1 event-converter/element-codecs.ts, mface.toSegment.
    onebot::Message message;
    require(
        !glz::read_json(
            message,
            R"([{"type":"image","data":{"file":"ab-abcdef.gif","url":"https://gxh.vip.qq.com/club/item/parcel/item/ab/abcdef/raw300.gif","summary":"[开心]","sub_type":0,"emoji_id":"abcdef","emoji_package_id":42,"key":"test-key"}}])"),
        "market face payload");
    require(onebot::is_sticker(message.front()) && onebot::render_plain(message) == "[表情: 开心]" &&
                onebot::render_plain(message, {{0, "开心的猫"}}) == "[表情: 开心的猫]",
            "market face renders as a sticker without double brackets");
    require(archive::collect_media(message).front().kind == archive::MediaKind::STICKER && sticker::sticker_urls(message).size() == 1,
            "market face is archived and learned as a sticker");
    const auto again = sticker::resend_segment(message);
    require(again && again->type == "image" && onebot::data_string(*again, "emoji_id") == "abcdef" &&
                onebot::data_integer(*again, "emoji_package_id") == 42 && onebot::data_string(*again, "key") == "test-key",
            "resending preserves market-face identity");
    message.front().data["summary"] = "开心";
    require(onebot::render_plain(message) == "[表情: 开心]", "unwrapped summaries also work");
}

void test_usage_helpers() {
    using sticker::ContextLine;
    const std::vector<ContextLine> lines{
        {.sender = 1, .name = "小明同学", .text = "小红你看 https://b23.tv/abc 这个"},
        {.sender = 2, .name = "小红", .text = "@小明同学 笑死 我的号是 123456789"},
        {.sender = 1, .name = "小明同学", .text = ""},
        {.text = "草", .self = true},
        {.sender = 3, .name = "阿", .text = std::string(100, 'x')},
    };
    const auto snippet = sticker::usage_snippet(lines, 2, "莉莉娅");
    require(snippet == "群友1: 群友2你看 [链接] 这个\n群友2: @某人 笑死 我的号是 [数字]\n群友1: [这张表情包]\n[SELF] 莉莉娅: 草\n群友3: " +
                           std::string(80, 'x') + "…\n",
            "speakers anonymised, names, links, mentions and numbers scrubbed, the sticker marked, long lines cut");
    require(sticker::usage_snippet({{.sender = 1, .text = "[图片]"}, {.sender = 2, .text = "[表情]"}}, 0, "莉莉娅") ==
                    "群友1: [这张表情包]\n群友2: [表情]\n" &&
                sticker::usage_snippet({{.sender = 1, .text = "好耶 [图片]"}}, 0, "莉莉娅") == "群友1: 好耶 [这张表情包]\n",
            "generic target placeholders collapse to the sticker marker while captions and surrounding media survive");

    require(!sticker::usage_due(2, 0) && sticker::usage_due(3, 0) && !sticker::usage_due(5, 3) && sticker::usage_due(6, 3) &&
                sticker::usage_due(30, 6) && !sticker::usage_due(200, 96),
            "inference at 3, 6, 12, 24, 48 and 96 snippets");

    auto usage = sticker::parse_usage(
        {test::tool_call("record_sticker_usage",
                         R"({"usage": "当被说中时发，表示心虚", "tags": "心虚，被戳穿,尴尬、装傻、无语、多余", "no_info": false})")});
    require(usage && usage->usage == "当被说中时发，表示心虚" && usage->tags == "心虚、被戳穿、尴尬、装傻、无语" && !usage->no_info,
            "the usage, at most five tags, one separator");
    usage = sticker::parse_usage({test::tool_call("record_sticker_usage", R"({"usage": "", "tags": "", "no_info": false})")});
    require(usage && usage->no_info, "an empty usage is no information");
    require(!sticker::parse_usage({test::text_answer("当……时发")}), "no tool call, no answer");

    store::Sticker known{.id = 5, .description = "猫摇头", .tags = "摇头", .usage = "当拒绝时发"};
    const std::vector<store::StickerEvidence> evidence{{.snippet = "群友1: 去吗\n群友2: [这张表情包]\n"},
                                                       {.snippet = "[SELF] 莉莉娅: [这张表情包]\n群友1: 啥意思\n", .own = true}};
    const auto request = sticker::build_usage_request("画面{description}标签{tags}{previous}群{groups}{contexts}{previous_instruction}",
                                                      known, evidence, 2, "莉莉娅");
    const auto *text = std::get_if<provider::TextPart>(&request.history.back().parts.front());
    require(text && text->text.contains("画面猫摇头") && text->text.contains("已有用法（高质量先验，保留核心含义）：当拒绝时发") &&
                text->text.contains("群2") && text->text.contains("【片段 2（她自己发的）】") &&
                text->text.contains("不要轻易推翻已有结论") && request.tools.size() == 1 && request.tools[0].name == "record_sticker_usage",
            "the request carries the picture, the previous usage and the snippets");

    store::Sticker corrected_empty{.id = 6, .description = "狗跑", .tags = "跑路", .modified_by = "USER", .usage = ""};
    const auto req_corr = sticker::build_usage_request("画面{description}标签{tags}{previous}群{groups}{contexts}{previous_instruction}",
                                                       corrected_empty, evidence, 1, "莉莉娅");
    const auto *corr_text = std::get_if<provider::TextPart>(&req_corr.history.back().parts.front());
    require(corr_text && corr_text->text.contains("本条目已经过人工或主模型修正") && corr_text->text.contains("tags 仅列新增标签"),
            "corrected stickers without usage still receive incremental instruction");

    require(sticker::render_candidates({known}, 0) == "s5 标签：摇头｜画面：猫摇头｜常用于：当拒绝时发\n", "candidates show the usage");
    require(sticker::embedding_inputs(known) == std::vector<std::string>({"摇头：猫摇头", "用法：当拒绝时发"}) &&
                sticker::lexical_text(known) == "摇头 猫摇头 当拒绝时发",
            "searches use the usage");
}

void test_usage_store() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    auto id = db->add_sticker({.sha1 = "u", .path = "stickers/u.png", .media_type = "image/png", .tags = "猫", .status = "registered"});
    require(id.has_value(), "add");
    for (int i = 0; i < 5; ++i) {
        auto after = db->add_sticker_evidence(*id, {.type = "group", .id = 7 + i % 2}, "片段" + std::to_string(i), i == 4, 100 + i, 3);
        require(after.has_value() && after->usage_count == i + 1, "snippets are counted");
    }
    auto kept = db->sticker_evidence(*id, 10);
    require(kept.has_value() && kept->size() == 3 && kept->front().snippet == "片段2" && kept->back().own && kept->back().chat.id == 7,
            "only the newest snippets stay, oldest first");
    require(db->set_sticker_usage(*id, "当……时发", "摇头、拒绝", 5).has_value(), "set usage");
    auto sticker = **db->sticker_by_id(*id);
    require(sticker.usage == "当……时发" && sticker.tags == "摇头、拒绝" && sticker.tags_by == "USAGE" && sticker.usage_inferred_count == 5,
            "usage and its tags are stored");
    require(db->set_sticker_usage(*id, std::nullopt, std::nullopt, 6).has_value(), "no information");
    sticker = **db->sticker_by_id(*id);
    require(sticker.usage == "当……时发" && sticker.usage_inferred_count == 6, "no information keeps the usage, counts the inference");
    require(person_edit(*db, *id, "人工", "人工描述") && db->set_sticker_usage(*id, "新用法", "机器标签", 7).has_value(), "edit");
    sticker = **db->sticker_by_id(*id);
    require(sticker.tags == "人工" && sticker.usage == "当……时发", "fresh corrections wait for sufficient new evidence");
    auto forgotten = db->delete_sticker_evidence_of_group(8);
    require(forgotten.has_value() && *forgotten == 1 && db->sticker_evidence(*id, 10)->size() == 2, "forget a group");
    require(db->describe_sticker(*id, "x", "y", "rejected").has_value() && db->sticker_evidence(*id, 10)->empty(),
            "a rejected sticker loses its snippets");

    // Test evidence window isolation with explicit boundary, including deleted evidence & out-of-order timestamps
    auto id2 = db->add_sticker({.sha1 = "u2", .path = "stickers/u2.png", .media_type = "image/png", .tags = "猫2", .status = "registered"});
    require(id2.has_value(), "add id2");
    for (int i = 0; i < 10; ++i) {
        std::ignore = db->add_sticker_evidence(*id2, {.type = "group", .id = 1}, "old_" + std::to_string(i), false, 200 + i, 50);
    }
    require(person_edit(*db, *id2, "人工标签", "人工描述"), "edit id2");
    const auto boundary = db->sticker_evidence_boundary(*id2);
    require(boundary.has_value() && *boundary > 0, "boundary recorded");

    // Add 10 snippets to group 2 and 14 snippets to group 3 (with timestamp earlier than old snippets)
    for (int i = 0; i < 10; ++i) {
        std::ignore = db->add_sticker_evidence(*id2, {.type = "group", .id = 2}, "new_g2_" + std::to_string(i), false, 100 + i, 50);
    }
    for (int i = 0; i < 14; ++i) {
        std::ignore = db->add_sticker_evidence(*id2, {.type = "group", .id = 3}, "new_g3_" + std::to_string(i), false, 150 + i, 50);
    }
    // Delete group 2 evidence (e.g. privacy forget-group)
    auto forgot_g2 = db->delete_sticker_evidence_of_group(2);
    require(forgot_g2.has_value() && *forgot_g2 == 10, "deleted 10 snippets from group 2");

    // Now in DB: 10 old snippets (group 1) and 14 new snippets (group 3). Total 24 snippets exist.
    // Querying with boundary and limit 48 returns ONLY the 14 new snippets; no old snippets leak.
    auto isolated = db->sticker_evidence(*id2, 48, *boundary);
    require(isolated.has_value() && isolated->size() == 14, "only post-boundary snippets survive deletion");
    for (const auto &item : *isolated) {
        require(item.snippet.starts_with("new_g3_"), "strictly no pre-correction snippets leaked");
    }

    // Test conservative fallback and upgrade backfill for pre-existing corrected stickers
    auto id3 = db->add_sticker({.sha1 = "u3", .path = "stickers/u3.png", .media_type = "image/png", .tags = "猫3", .status = "registered"});
    require(id3.has_value(), "add id3");
    for (int i = 0; i < 5; ++i) {
        std::ignore = db->add_sticker_evidence(*id3, {.type = "group", .id = 1}, "pre_upgrade_" + std::to_string(i), false, 100 + i, 50);
    }
    // Simulate pre-upgrade sticker edited by USER without a record in sticker_evidence_boundaries
    require(person_edit(*db, *id3, "预升级人工标签", "预升级描述"), "edit id3");
    // Manually remove boundary record to simulate a pre-upgrade database state
    require(db->database.execute("DELETE FROM sticker_evidence_boundaries WHERE sticker_id = " + std::to_string(*id3)).has_value(),
            "delete boundary record");
    // Querying boundary must conservatively fallback to max existing evidence id
    auto fallback_bound = db->sticker_evidence_boundary(*id3);
    require(fallback_bound.has_value() && *fallback_bound > 0, "conservative fallback boundary found");
    // Add new post-upgrade evidence
    for (int i = 0; i < 3; ++i) {
        std::ignore = db->add_sticker_evidence(*id3, {.type = "group", .id = 2}, "post_upgrade_" + std::to_string(i), false, 200 + i, 50);
    }
    auto post_upgrade_evidence = db->sticker_evidence(*id3, 20, *fallback_bound);
    require(post_upgrade_evidence.has_value() && post_upgrade_evidence->size() == 3, "fallback boundary isolates pre-upgrade snippets");
    for (const auto &item : *post_upgrade_evidence) {
        require(item.snippet.starts_with("post_upgrade_"), "no pre-upgrade snippets leaked");
    }
}

onebot::MessageEvent group_message(i64 group, i64 user, std::string name, onebot::Message message) {
    return {.message_type = "group",
            .user_id = user,
            .group_id = group,
            .sender = {.user_id = user, .nickname = std::move(name)},
            .message = std::move(message)};
}

lighter::Task<> test_sightings() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    StickerConfig config{.enabled = true, .exclude_groups = {99}};
    std::vector<lighter::Task<>> spawned;
    sticker::Collector collector(config, "data", *db, [&spawned](lighter::Task<> task) { spawned.push_back(std::move(task)); });
    i64 clock = 1'000;
    collector.now = [&clock] { return clock; };
    collector.self_name = "莉莉娅";
    auto state = std::make_shared<test::FakeProvider::State>();
    state->answer = [](const provider::History &, const std::vector<provider::ToolDefinition> &) {
        return std::optional<std::vector<provider::OutputItem>>{
            {test::tool_call("record_sticker_usage", R"({"usage": "当拒绝别人时发", "tags": "拒绝、不要", "no_info": false})")}};
    };
    collector.helper = test::fake_provider(state);
    auto id = db->add_sticker({.sha1 = "s", .path = "stickers/s.png", .media_type = "image/png", .tags = "猫", .status = "registered"});
    require(id.has_value(), "add");

    onebot::Segment sticker{.type = "image"};
    sticker.data["url"] = "https://multimedia.nt.qq.com.cn/s";
    sticker.data["sub_type"] = i64{1};
    for (int round = 0; round < 3; ++round) {
        clock += 700; // older lines have left the group's recent ones
        collector.observe(group_message(7, 2001, "阿明", {onebot::text_segment("一起去吃饭吗")}), 10);
        ++clock;
        collector.observe(group_message(7, 2002, "小红", {sticker}), 10);
        require(collector.sightings.size() == 1 && collector.sightings.back().before.size() == 1, "a sighting opens with the line before");
        require(collector.sightings.back().line.text == "[表情]", "sticker target uses the sticker placeholder");
        // Pure media spam must not consume any of the following evidence slots.
        for (int i = 0; i < 5; ++i) collector.observe(group_message(7, 2003, "路人", {onebot::Segment{.type = "image"}}), 10);
        require(collector.sightings.back().after.empty() && collector.recent[7].size() == 1,
                "pure placeholders do not displace useful usage evidence");
        // collect() would download it and fill in the id.
        *collector.sightings.back().sticker_id = *id;
        collector.observe(group_message(7, 2001, "阿明", {onebot::text_segment("好吧")}), 10);
        collector.observe(group_message(99, 2003, "外人", {onebot::text_segment("别的群")}), 10);
        ++clock;
        require(collector.sightings.size() == 1, "it waits for more lines after it (excluded groups do not count)");
        clock += 200;
        collector.observe(group_message(8, 2004, "路人", {onebot::text_segment("另一个群")}), 10);
        require(collector.sightings.empty(), "after its window any group's message closes it");
    }
    auto evidence = db->sticker_evidence(*id, 20);
    require(evidence.has_value() && evidence->size() == 3 &&
                evidence->front().snippet == "群友1: 一起去吃饭吗\n群友2: [这张表情包]\n群友1: 好吧\n",
            "each sighting leaves an anonymised snippet");
    require(spawned.size() == 4, "three downloads, then one inference at three snippets");
    co_await std::move(spawned.back());
    auto learned = **db->sticker_by_id(*id);
    require(learned.usage == "当拒绝别人时发" && learned.tags == "拒绝、不要" && learned.usage_inferred_count == 3 &&
                state->requests.size() == 1,
            "the usage is learned from the snippets");

    // Her own sticker: the reactions after it are its evidence.
    clock += 700;
    collector.observe_own_text(7, "我不去");
    collector.observe_own(7, *id);
    collector.observe(group_message(7, 2001, "阿明", {onebot::text_segment("啥意思")}), 10);
    clock += 200;
    collector.observe(group_message(8, 2004, "路人", {onebot::text_segment("嗯")}), 10);
    evidence = db->sticker_evidence(*id, 20);
    require(evidence->size() == 4 && evidence->back().own &&
                evidence->back().snippet.contains("[SELF] 莉莉娅: 我不去\n[SELF] 莉莉娅: [这张表情包]\n群友1: 啥意思"),
            "her own sticker is a sighting with the reactions to it");

    // Verify Collector::infer_usage end-to-end excludes pre-correction evidence
    require(db->edit_sticker_model(*id, "人工标签", "人工描述", "一只猫").has_value(), "correction in sightings");
    for (int i = 0; i < 24; ++i) {
        std::ignore = db->add_sticker_evidence(*id, {.type = "group", .id = 9}, "新使用片段_" + std::to_string(i), false, 2000 + i, 50);
    }
    co_await collector.infer_usage(**db->sticker_by_id(*id));
    const auto &last_history = state->requests.back();
    const auto *usage_text = std::get_if<provider::TextPart>(&last_history.back().parts.front());
    require(usage_text && usage_text->text.contains("新使用片段_") && !usage_text->text.contains("一起去吃饭吗") &&
                !usage_text->text.contains("我不去"),
            "end-to-end inference strictly excludes pre-correction evidence");
}

lighter::Task<> test_learning() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    StickerConfig config{.enabled = true};
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lilia-sticker-" + net::sha1_hex(std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())));
    std::filesystem::create_directories(dir);
    sticker::Collector collector(config, dir, *db, [](lighter::Task<>) {});
    auto state = std::make_shared<test::FakeProvider::State>();
    std::string answer = "描述：猫摇头\n标签：摇头\n画风：真人\n适合：是";
    state->answer = [&answer](const provider::History &, const std::vector<provider::ToolDefinition> &) {
        return std::optional<std::vector<provider::OutputItem>>{{test::text_answer(answer)}};
    };
    collector.vision = test::fake_provider(state);
    const auto bytes = *net::base64_decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==");
    auto id = db->add_sticker({.sha1 = net::sha1_hex(bytes), .path = "test.gif", .media_type = "image/gif"});
    require(id.has_value(), "insert");
    {
        std::ofstream file(dir / "test.gif", std::ios::binary);
        file << bytes;
    }
    co_await collector.tag(**db->sticker_by_id(*id), bytes, "");
    auto pending = **db->sticker_by_id(*id);
    require(pending.status == "pending" && pending.style == "真人" && !pending.description.empty() && pending.tags == "摇头" &&
                std::filesystem::exists(dir / "test.gif"),
            "unpopular usable sticker keeps metadata and file");
    const auto calls = state->requests.size();
    auto listener = lighter::Tcp::listen("127.0.0.1", 0, {}, lighter::EventLoop::current());
    require(listener.has_value(), "listen");
    auto port = lighter::Tcp::local_port(*listener);
    require(port.has_value(), "port");
    auto serve = [&]() -> lighter::Task<> {
        for (int i = 0; i < 2; ++i) {
            auto accepted = co_await listener->accept();
            require(accepted.has_value(), "accept");
            auto connection = *std::move(accepted);
            std::string request;
            while (!request.contains("\r\n\r\n")) {
                auto chunk = co_await connection.read();
                require(chunk.has_value() && !chunk->empty(), "read headers");
                request += *chunk;
            }
            const auto response = std::format("HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", bytes.size(), bytes);
            require((co_await connection.write(std::span<const char>(response.data(), response.size()))).has_value(), "respond");
        }
    };
    lighter::TaskGroup tasks(lighter::EventLoop::current());
    tasks.spawn(serve());
    const auto url = std::format("http://127.0.0.1:{}/sticker", *port);
    co_await collector.collect(url, "");
    require((**db->sticker_by_id(*id)).status == "pending", "second sighting still waits");
    co_await collector.collect(url, "");
    co_await tasks.join();
    auto promoted = **db->sticker_by_id(*id);
    require(promoted.status == "registered" && promoted.seen == 3 && state->requests.size() == calls && promoted.style == "真人",
            "updated third sighting promotes without vision");
    answer = "描述：黄脸\n标签：笑\n画风：黄豆\n适合：否";
    co_await collector.tag(promoted, bytes, "");
    require((**db->sticker_by_id(*id)).status == "rejected" && !std::filesystem::exists(dir / "test.gif"), "unfit deletes file");
    std::filesystem::remove(dir);
}

lighter::Task<> test_describe() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    StickerConfig config{.enabled = true};
    sticker::Collector collector(config, "data", *db, [](lighter::Task<>) {});
    collector.now = [] { return i64{1'000}; };
    auto state = std::make_shared<test::FakeProvider::State>();
    state->answer = [](const provider::History &, const std::vector<provider::ToolDefinition> &) {
        return std::optional<std::vector<provider::OutputItem>>{
            {test::text_answer("描述：一只猫在摇头\n标签：摇头、拒绝\n画风：可爱\n适合：是")}};
    };
    collector.vision = test::fake_provider(state);
    const auto gif = *net::base64_decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==");
    auto id = db->add_sticker({.sha1 = "g", .path = "stickers/g.gif", .media_type = "image/gif"});
    require(id.has_value(), "add a GIF sticker");
    const auto tagged = co_await collector.describe(**db->sticker_by_id(*id), gif, "");
    require(tagged && tagged->tags == "摇头、拒绝", "the answer is read");
    const auto &parts = state->requests.back().back().parts;
    const auto *picture = std::get_if<provider::ImagePart>(&parts.front());
    const auto *prompt = std::get_if<provider::TextPart>(&parts.back());
    require(parts.size() == 2 && picture && picture->media_type == "image/gif" && prompt, "a GIF goes whole");
    require(!prompt->text.contains("无语、震惊、开心"), "no example tags to copy");

    // Two tiny frames exercise the per-call budget without a large allocation.
    auto animation = gif;
    animation.pop_back();
    animation.append(gif.substr(19)); // image descriptor, data and trailer
    const auto before = state->requests.size();
    require(!(co_await collector.describe(**db->sticker_by_id(*id), animation, "", 1)) && state->requests.size() == before,
            "describe forwards the explicit total pixel cap before calling vision");
    require((co_await collector.describe(**db->sticker_by_id(*id), animation, "", 2)).has_value(),
            "describe forwards a sufficient pixel budget");
    require((co_await collector.describe(**db->sticker_by_id(*id), animation, "")).has_value(),
            "describe retains its safe default after an override");

    // Tagging respects the background budget and a person's edits.
    require(person_edit(*db, *id, "人工标签", "人工描述"), "edit");
    co_await collector.tag(**db->sticker_by_id(*id), gif, "");
    auto edited = **db->sticker_by_id(*id);
    require(edited.tags == "人工标签" && edited.description == "人工描述" && edited.status == "registered" && edited.style == "可爱" &&
                edited.modified_by == "USER",
            "machine tagging keeps a person's edit but moves the status");
    const auto calls = state->requests.size();
    collector.background_budget = 1;
    std::ignore = db->add_llm_call({.time = 999, .chat = {.type = "learn", .id = 1}, .model = "m", .input_tokens = 5});
    co_await collector.tag(**db->sticker_by_id(*id), gif, "");
    require(state->requests.size() == calls, "no tagging over the background budget");
}

void test_parse_tagging() {
    auto tagged = sticker::parse_tagging("描述：一只猫瞪大眼睛，配字\"啊？\"\n标签：震惊、无语\n适合：是");
    require(tagged && tagged->description == "一只猫瞪大眼睛，配字\"啊？\"" && tagged->tags == "震惊、无语" && tagged->usable,
            "three lines, full-width colons");
    tagged = sticker::parse_tagging("  描述: 聊天记录截图\n标签: 截图\n适合: 否  ");
    require(tagged && !tagged->usable && tagged->description == "聊天记录截图", "ASCII colons and a refusal");
    require(tagged->style.empty(), "legacy prompt has no style");
    for (const auto style : {"动漫", "可爱", "黄豆", "熊猫头", "真人", "其他", "unknown"}) {
        tagged = sticker::parse_tagging(std::string("描述：猫\n标签：摇头\n画风：") + style + "\n适合：是");
        require(tagged && tagged->style == (std::string_view(style) == "unknown" ? "" : style), "known styles only");
    }
    StickerConfig config;
    for (const auto style : {"动漫", "可爱", "黄豆", "熊猫头", "真人", "其他", ""}) {
        sticker::Tagged answer{.style = style, .usable = true};
        const bool preferred = std::string_view(style) == "动漫" || std::string_view(style) == "可爱";
        require(sticker::learning_status(answer, 1, config) == (preferred ? "registered" : "pending"), "style gate");
        require(sticker::learning_status(answer, 3, config) == "registered", "popular styles register");
        answer.usable = false;
        require(sticker::learning_status(answer, 100, config) == "rejected", "unfit always rejected");
    }
    config.preferred_styles = {"真人"};
    config.other_style_min_seen = 5;
    require(sticker::learning_status({.style = "真人", .usable = true}, 1, config) == "registered" &&
                sticker::learning_status({.style = "动漫", .usable = true}, 4, config) == "pending",
            "custom gate");
    require(!sticker::parse_tagging("这是一张猫的表情包"), "free text is no answer");
    require(!sticker::parse_tagging("描述：\n标签：无\n适合：是"), "an empty description is no answer");
}

void test_urls() {
    onebot::Segment sticker{.type = "image"};
    sticker.data["url"] = "https://multimedia.nt.qq.com.cn/a";
    sticker.data["sub_type"] = i64{1};
    onebot::Segment photo{.type = "image"};
    photo.data["url"] = "https://multimedia.nt.qq.com.cn/b";
    photo.data["sub_type"] = i64{0};
    onebot::Segment mface{.type = "mface"};
    mface.data["url"] = "https://gxh.vip.qq.com/c";
    onebot::Segment local{.type = "mface"};
    local.data["url"] = "file:///tmp/x";
    require(sticker::sticker_urls({sticker, photo, mface, local, onebot::text_segment("hi")}) ==
                std::vector<std::string>({"https://multimedia.nt.qq.com.cn/a", "https://gxh.vip.qq.com/c"}),
            "stickers and mface with http(s) urls; photos and other urls are skipped");
}

void test_sample() {
    std::vector<store::Sticker> pool;
    for (i64 i = 0; i < 10; ++i) pool.push_back({.id = i, .description = "d" + std::to_string(i), .tags = "t"});
    std::mt19937 rng(5);
    const auto picked = sticker::sample(pool, 20, rng);
    require(picked.size() == 10, "never more than the pool");
    std::set<i64> ids;
    for (const auto &sticker : picked) ids.insert(sticker.id);
    require(ids.size() == 10, "sampled without replacement");
    int seen = 0;
    for (int i = 0; i < 300; ++i) seen += sticker::sample(pool, 1, rng).front().id == 3;
    require(seen > 10 && seen < 90, "uniform sampling, not a popularity weight");
}

void test_finding() {
    std::vector<store::Sticker> pool{
        {.id = 1, .sha1 = "a", .description = "猫在转圈", .tags = "开心、好耶"},
        {.id = 2, .sha1 = "b", .description = "猫瞪眼，配字\"啊？\"", .tags = "无语、震惊"},
        {.id = 3, .sha1 = "c", .description = "熊猫头摊手", .tags = "无语、无奈"},
        {.id = 4, .sha1 = "d", .description = "狗狗无语", .tags = "无奈"},
    };
    std::mt19937 rng(7);
    const auto found = sticker::match(pool, "无语/震惊", 3, rng);
    require(found.size() == 3 && found[0].id == 2, "the sticker matching more words comes first");
    require(std::set<i64>{found[1].id, found[2].id} == std::set<i64>{3, 4},
            "one-word matches fill the rest in random order, not by popularity");
    require(sticker::match(pool, "晚安", 2, rng).size() == 2, "nothing matched: a sample fills up");

    require(sticker::embedding_text(pool[1]) == "无语、震惊：猫瞪眼，配字\"啊？\"", "embedded as tags and description");

    require(sticker::parse_handle("s12") == 12 && sticker::parse_handle("#s3") == 3 && sticker::parse_handle(" 7 ") == 7 &&
                !sticker::parse_handle("s1x") && !sticker::parse_handle("无语"),
            "sticker numbers");
    pool[1].last_used = 1000;
    require(sticker::render_candidates({pool[1], pool[0]}, 2000) ==
                "s2 标签：无语、震惊｜画面：猫瞪眼，配字\"啊？\"（她一天内发过）\ns1 标签：开心、好耶｜画面：猫在转圈\n",
            "candidates by number, recent ones marked");
}

void test_resend() {
    onebot::Segment sticker{.type = "image"};
    sticker.data["url"] = "https://multimedia.nt.qq.com.cn/a";
    sticker.data["sub_type"] = i64{1};
    const auto again = sticker::resend_segment({sticker});
    require(again && again->type == "image" && onebot::data_string(*again, "file") == "https://multimedia.nt.qq.com.cn/a" &&
                onebot::data_integer(*again, "sub_type") == 1,
            "an image sticker goes again by its url");
    onebot::Segment mface{.type = "mface"};
    mface.data["emoji_id"] = "abc";
    require(sticker::resend_segment({mface}) && sticker::resend_segment({mface})->type == "mface", "an mface goes as it came");
    onebot::Segment photo{.type = "image"};
    photo.data["url"] = "https://multimedia.nt.qq.com.cn/b";
    require(!sticker::resend_segment({photo}) && !sticker::resend_segment({sticker, onebot::text_segment("草")}) &&
                !sticker::resend_segment({onebot::text_segment("6")}),
            "photos, stickers with words and text are not stickers to resend");
}

void test_store_and_pool() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");
    constexpr i64 k_day = 86'400;
    const i64 clock = 100 * k_day;
    std::map<std::string, i64> ids;
    const auto add = [&](std::string sha1) {
        auto id = db->add_sticker({.sha1 = sha1, .path = "stickers/x", .media_type = "image/png"});
        require(id.has_value(), "add sticker");
        ids[sha1] = *id;
        return **db->sticker_by_id(*id);
    };
    const auto h0 = add("h0");
    const auto h1 = add("h1");
    require((*db->sticker_by_hash("h1"))->id == ids["h1"] && !*db->sticker_by_hash("nope"), "look up by hash");
    require(h0.status == "pending" && h1.status == "pending", "a new sticker starts pending");

    // There is no pool cap: every fit sticker becomes a candidate.
    for (int i = 2; i < 240; ++i)
        require(db->describe_sticker(ids[add("h" + std::to_string(i)).sha1], "", "", "registered").has_value(), "register");
    require(db->describe_sticker(h0.id, "", "", "registered").has_value() && db->describe_sticker(h1.id, "", "", "registered").has_value(),
            "register");
    require(db->stickers("registered")->size() == 240, "every fit sticker is registered, with no cap");

    // Counts are kept for display only; they no longer drive a heat.
    auto seen = **db->sticker_by_hash("h1");
    for (int i = 0; i < 3; ++i) {
        auto next = db->sticker_seen(seen.id, clock);
        require(next.has_value(), "seen");
        seen = *next;
    }
    require(seen.seen == 4 && seen.last_seen == clock, "each sighting is counted");
    require(db->sticker_used(seen.id, clock).has_value(), "sent");
    require((*db->sticker_by_hash("h1"))->used == 1 && (*db->sticker_by_hash("h1"))->last_used == clock, "a send is counted");

    // The main model's correction outlasts machine tagging and usage inference.
    require(db->edit_sticker_model(ids["h1"], "人工标签、无语", "当群友犯蠢时发，表示又气又笑", "一只猫摇头").has_value(), "model edit");
    auto edited = **db->sticker_by_hash("h1");
    require(edited.tags_by == "MODEL" && edited.modified_by == "MODEL" && edited.usage.find("犯蠢") != std::string::npos &&
                edited.description == "一只猫摇头",
            "model-edited fields are kept");
    require(db->describe_sticker(ids["h1"], "机器描述", "机器标签", "registered", "动漫").has_value(), "machine tag");
    require(db->set_sticker_usage(ids["h1"], "自动用法", "自动标签", 10).has_value(), "machine usage");
    edited = **db->sticker_by_hash("h1");
    require(edited.tags == "人工标签、无语" && edited.usage.find("犯蠢") != std::string::npos && edited.description == "一只猫摇头" &&
                edited.style == "动漫",
            "machine tagging and usage do not overwrite the model's correction");

    require(db->set_sticker_usage(ids["h1"], "新场景", "新标签", 24).has_value(), "evolve corrected prior");
    edited = **db->sticker_by_hash("h1");
    require(edited.tags.find("人工标签") != std::string::npos && edited.tags.find("新标签") != std::string::npos &&
                edited.usage.find("犯蠢") != std::string::npos && edited.usage.find("新场景") != std::string::npos,
            "rich new evidence supplements the corrected prior");

    require(db->set_sticker_usage(ids["h1"], "新场景", "无语、语", 48).has_value(), "evolve with tag deduplication");
    edited = **db->sticker_by_hash("h1");
    require(edited.tags == "人工标签、无语、新标签、语" && edited.usage.find("新场景") != std::string::npos,
            "deduplicate tags by item without false positive substring collisions");

    // A person's edit is protected the same way for tags and description.
    require(person_edit(*db, ids["h2"], "人工", "人工"), "person edit");
    require(db->describe_sticker(ids["h2"], "机器", "机器", "registered").has_value(), "machine tag");
    const auto human = **db->sticker_by_hash("h2");
    require(human.tags == "人工" && human.description == "人工", "a person's fields stay");
    require(db->set_sticker_usage(ids["h2"], "用法", "标签", 10).has_value(), "insufficient evidence ignored after human edit");
    require((*db->sticker_by_hash("h2"))->usage.empty() && (*db->sticker_by_hash("h2"))->tags == "人工",
            "human edit resets evidence window");
    require(db->set_sticker_usage(ids["h2"], "新用法", "标签", 25).has_value(), "evolve human edit after 24 snippets");
    require((*db->sticker_by_hash("h2"))->usage == "新用法" && (*db->sticker_by_hash("h2"))->tags == "人工、标签",
            "human edit evolves after 24 snippets");
    require(db->describe_sticker(ids["h0"], "猫", "无语", "rejected").has_value() && (*db->sticker_by_hash("h0"))->status == "rejected",
            "tagging sets the status");
}

void test_merge_stickers() {
    auto db = store::Store::open_memory();
    require(db.has_value(), "open");

    auto id1_res = db->add_sticker({
        .sha1 = "sha1_s1",
        .path = "stickers/s1.png",
        .media_type = "image/png",
        .description = "猫猫摇头",
        .tags = "猫猫、摇头",
        .status = "registered",
        .seen = 5,
        .used = 2,
        .first_seen = 100,
        .last_seen = 200,
        .last_used = 150,
        .usage = "表示拒绝",
    });
    require(id1_res.has_value(), "add s1");
    const i64 id1 = *id1_res;

    auto id2_res = db->add_sticker({
        .sha1 = "sha1_s2",
        .path = "stickers/s2.png",
        .media_type = "image/png",
        .description = "小猫晃脑袋",
        .tags = "摇头、可爱、无语",
        .status = "registered",
        .seen = 3,
        .used = 1,
        .first_seen = 80,
        .last_seen = 250,
        .last_used = 180,
        .usage = "当无语时发",
    });
    require(id2_res.has_value(), "add s2");
    const i64 id2 = *id2_res;

    // Add evidence and boundaries to both
    std::ignore = db->add_sticker_evidence(id1, {.type = "group", .id = 1}, "evidence s1", false, 120, 10);
    std::ignore = db->add_sticker_evidence(id2, {.type = "group", .id = 1}, "evidence s2", false, 130, 10);
    require(db->edit_sticker_model(id1, "猫猫、摇头", "表示拒绝", "猫猫摇头").has_value(), "model edit for s1");
    require(db->edit_sticker_model(id2, "摇头、可爱、无语", "当无语时发", "小猫晃脑袋").has_value(), "model edit for s2");

    auto s1_before = **db->sticker_by_id(id1);
    auto s2_before = **db->sticker_by_id(id2);
    const i64 s1_delta_before = s1_before.usage_count - s1_before.usage_inferred_count;

    // Verify error conditions:
    // 1. self-merge
    auto err_self = db->merge_stickers(id1, {id1});
    require(err_self.has_error(), "self-merge must fail");

    // 2. non-existent sticker
    auto err_target_missing = db->merge_stickers(9999, {id2});
    require(err_target_missing.has_error(), "missing target must fail");
    auto err_dup_missing = db->merge_stickers(id1, {9999});
    require(err_dup_missing.has_error(), "missing duplicate must fail");

    // 3. already rejected sticker
    auto id_rej_res = db->add_sticker({
        .sha1 = "sha1_rej",
        .path = "stickers/rej.png",
        .media_type = "image/png",
        .status = "rejected",
    });
    require(id_rej_res.has_value(), "add rejected sticker");
    const i64 id_rej = *id_rej_res;
    auto err_dup_rejected = db->merge_stickers(id1, {id_rej});
    require(err_dup_rejected.has_error(), "already rejected duplicate must fail");
    auto err_target_rejected = db->merge_stickers(id_rej, {id2});
    require(err_target_rejected.has_error(), "rejected target must fail");

    // 4. Successful merge
    auto merge_ok = db->merge_stickers(id1, {id2});
    require(merge_ok.has_value(), "successful merge");

    auto s1_after = **db->sticker_by_id(id1);
    auto s2_after = **db->sticker_by_id(id2);

    // Counts summed
    require(s1_after.seen == s1_before.seen + s2_before.seen, "seen summed");
    require(s1_after.used == s1_before.used + s2_before.used, "used summed");
    require(s1_after.first_seen == std::min(s1_before.first_seen, s2_before.first_seen), "first_seen min");
    require(s1_after.last_seen == std::max(s1_before.last_seen, s2_before.last_seen), "last_seen max");
    require(s1_after.last_used == std::max(s1_before.last_used, s2_before.last_used), "last_used max");

    // usage delta preserved
    require(s1_after.usage_count == s1_before.usage_count + s2_before.usage_count, "usage_count increased by dup usage_count");
    require(s1_after.usage_inferred_count == s1_before.usage_inferred_count + s2_before.usage_count,
            "usage_inferred_count increased by dup usage_count");
    require(s1_after.usage_count - s1_after.usage_inferred_count == s1_delta_before, "uninferred delta preserved");

    // Tags merged and deduplicated
    require(s1_after.tags == "猫猫、摇头、可爱、无语", "tags merged and deduplicated: " + s1_after.tags);

    // Usage: target had usage "表示拒绝", so keeps its usage
    require(s1_after.usage == "表示拒绝", "target usage kept when non-empty");

    // Duplicate status rejected, description prefixed
    require(s2_after.status == "rejected", "duplicate status rejected");
    require(s2_after.description == std::format("[duplicate of s{}] {}", id1, s2_before.description),
            "duplicate description prefixed: " + s2_after.description);

    // Duplicate evidence and boundary wiped
    auto s2_ev = db->sticker_evidence(id2, 10);
    require(s2_ev.has_value() && s2_ev->empty(), "duplicate evidence wiped");
    auto s2_bnd = db->sticker_evidence_boundary(id2);
    require(s2_bnd.has_value() && *s2_bnd == 0, "duplicate boundary wiped");

    // Target evidence remains intact
    auto s1_ev = db->sticker_evidence(id1, 10);
    require(s1_ev.has_value() && !s1_ev->empty(), "target evidence preserved");

    // Test usage adoption when target usage is empty
    auto id3_res = db->add_sticker({
        .sha1 = "sha1_s3",
        .path = "stickers/s3.png",
        .media_type = "image/png",
        .status = "registered",
        .usage = "",
    });
    auto id4_res = db->add_sticker({
        .sha1 = "sha1_s4",
        .path = "stickers/s4.png",
        .media_type = "image/png",
        .status = "registered",
    });
    require(id3_res.has_value() && id4_res.has_value(), "add s3 and s4");
    require(db->edit_sticker_model(*id4_res, "", "当赞同对方时发", "").has_value(), "set usage for s4");
    require(db->merge_stickers(*id3_res, {*id4_res}).has_value(), "merge s4 into s3");
    auto s3_after = **db->sticker_by_id(*id3_res);
    require(s3_after.usage == "当赞同对方时发", "target adopts duplicate usage when target usage empty");

    // Test multi-duplicate vector overload
    auto id5_res = db->add_sticker({.sha1 = "s5", .path = "s5.png", .media_type = "image/png", .status = "registered", .seen = 1});
    auto id6_res = db->add_sticker({.sha1 = "s6", .path = "s6.png", .media_type = "image/png", .status = "registered", .seen = 2});
    auto id7_res = db->add_sticker({.sha1 = "s7", .path = "s7.png", .media_type = "image/png", .status = "registered", .seen = 3});
    require(db->merge_stickers(*id5_res, std::vector<i64>{*id6_res, *id7_res}).has_value(), "merge multiple duplicates");
    auto s5_after = **db->sticker_by_id(*id5_res);
    require(s5_after.seen == 6, "multi-merge seen summed");
    require((**db->sticker_by_id(*id6_res)).status == "rejected" && (**db->sticker_by_id(*id7_res)).status == "rejected",
            "both duplicates rejected");
}

} // namespace

int main() {
    try {
        test_snowluma_market_face();
        test_parse_tagging();
        test_urls();
        test_sample();
        test_finding();
        test_resend();
        test_store_and_pool();
        test_merge_stickers();
        lighter::EventLoop loop;
        test_usage_helpers();
        test_usage_store();
        auto learning = test_learning();
        loop.schedule(learning);
        loop.run();
        std::ignore = learning.value();
        auto task = test_describe();
        loop.schedule(task);
        loop.run();
        std::ignore = task.value();
        auto sightings = test_sightings();
        loop.schedule(sightings);
        loop.run();
        std::ignore = sightings.value();
        return 0;
    } catch (const std::exception &e) {
        std::fputs(e.what(), stderr);
        std::fputc('\n', stderr);
        return 1;
    }
}
