// SPDX-License-Identifier: AGPL-3.0-only
// The program's pure functions: values in, values out, no window, no network.
import std;
import splice;
import gtest;
import mux.core;
import mux.logic.text;
import mux.logic.search;
import mux.logic.reading;
import mux.logic.drafts;
import mux.logic.links;
import mux.logic.messages;
import mux.logic.forwarding;
import mux.logic.blurhash;
import mux.logic.formatting;
import mux.logic.reactions;
import mux.plugin.typing.types;
import mux.plugin.encryption.types;
import mux.levels;
import mux.plugin.threads.model;

#include "gtest/gtest-macros.h"

namespace {

using namespace mux;

const conversation_id with_juliet{{protocol::xmpp{}, "romeo@example.com"}, "juliet@example.com"};

message said(std::string id, std::string text, bool outgoing = false, int minute = 0) {
  return message{.in = with_juliet,
                 .id = std::move(id),
                 .sender = outgoing ? "romeo@example.com" : "juliet@example.com",
                 .at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::minutes(minute)),
                 .body = {std::move(text), std::nullopt},
                 .outgoing = outgoing};
}

TEST(Text, FoldsLatinGreekAndCyrillic) {
  EXPECT_EQ(logic::folded("Hello"), "hello");
  EXPECT_EQ(logic::folded("ПРИВЕТ Ёж"), "привет ёж");
  EXPECT_EQ(logic::folded("ΣΩΜΑ"), "σωμα");
  EXPECT_EQ(logic::folded("日本"), "日本");
}

TEST(Text, AnAddressSaysItsProtocol) {
  EXPECT_EQ(logic::account_of("@me:example.org"), (account_id{protocol::matrix{}, "@me:example.org"}));
  EXPECT_EQ(logic::account_of("me@example.org"), (account_id{protocol::xmpp{}, "me@example.org"}));
}

TEST(Search, FindsInAnyCaseNewestFirst) {
  std::map<std::string, message> all;
  all.emplace("a", said("a", "Meet at the Café", false, 1));
  all.emplace("b", said("b", "nothing here", false, 2));
  all.emplace("c", said("c", "the café is closed", false, 3));
  auto gone = said("d", "café", false, 4);
  gone.redacted = true;
  all.emplace("d", gone);
  EXPECT_EQ(logic::found_in(all, "CAFÉ"), (std::vector<std::string>{"c", "a"}));
  EXPECT_TRUE(logic::found_in(all, "").empty());
}

TEST(Search, StepsHeldAtTheEnds) {
  EXPECT_EQ(logic::stepped(std::nullopt, 3, true), 0u);
  EXPECT_EQ(logic::stepped(0, 3, true), 1u);
  EXPECT_EQ(logic::stepped(2, 3, true), 2u);
  EXPECT_EQ(logic::stepped(0, 3, false), 0u);
  EXPECT_EQ(logic::stepped(std::nullopt, 0, true), std::nullopt);
}

TEST(Reading, ReadUpToTheNewestFromSomeoneElse) {
  conversation chat;
  chat.timeline = {said("1", "hi", false), said("2", "hello", false), said("3", "mine", true)};
  EXPECT_EQ(logic::to_mark_read(chat), std::optional<std::string>("2"));
  chat.read_up_to = "2";
  EXPECT_EQ(logic::to_mark_read(chat), std::nullopt);
}

// Read as far as it was seen: the newest from someone else up to what was
// on screen, and never back from what was read.
TEST(Reading, ReadUpToWhatWasSeenOnly) {
  conversation chat;
  chat.timeline = {said("1", "hi", false), said("2", "hello", false), said("3", "mine", true),
                   said("4", "later", false)};
  chat.read_up_to = "1";
  EXPECT_EQ(logic::read_up_to_seen(chat, "3"), std::optional<std::string>("2"));
  EXPECT_EQ(logic::read_up_to_seen(chat, "1"), std::nullopt);
  EXPECT_EQ(logic::read_up_to_seen(chat, "4"), std::optional<std::string>("4"));
  chat.read_up_to = "4";
  EXPECT_EQ(logic::read_up_to_seen(chat, "2"), std::nullopt);
  // A window away from the newest, without what is read: nothing said.
  chat.read_up_to = "9";
  chat.detached = true;
  EXPECT_EQ(logic::read_up_to_seen(chat, "4"), std::nullopt);
}

TEST(Reading, MarkAllReadDoesNotMoveBehindAnOutgoingReceipt) {
  conversation chat;
  chat.timeline = {said("1", "incoming"), said("2", "outgoing", true)};
  chat.read_up_to = "2";
  EXPECT_EQ(logic::to_mark_read(chat), std::nullopt);
}

TEST(Reading, TypingSaidAtMostEveryTwentySeconds) {
  using clock = std::chrono::steady_clock;
  const auto yes = [](const conversation_id&) { return true; };
  const clock::time_point t0{};
  auto step = plugins::typing::typing_after({}, true, with_juliet, t0, yes);
  ASSERT_EQ(step.say.size(), 1u);
  EXPECT_TRUE(spl::visit(spl::overloaded{[](const plugins::typing::typing_said::started&) { return true; },
                                    [](const plugins::typing::typing_said::stopped&) { return false; }},
                         step.say[0]));
  // Still typing a little later: nothing said again.
  auto again = plugins::typing::typing_after(step.next, true, with_juliet, t0 + std::chrono::seconds(5), yes);
  EXPECT_TRUE(again.say.empty());
  // Stopped: said.
  auto stop = plugins::typing::typing_after(again.next, false, with_juliet, t0 + std::chrono::seconds(6), yes);
  ASSERT_EQ(stop.say.size(), 1u);
  EXPECT_FALSE(stop.next.in.has_value());
  // Not allowed by privacy: nothing said at all.
  const auto no = [](const conversation_id&) { return false; };
  EXPECT_TRUE(plugins::typing::typing_after({}, true, with_juliet, t0, no).say.empty());
}

TEST(Drafts, KeptAndReadBack) {
  logic::drafts_t drafts;
  EXPECT_TRUE(logic::keep_draft(drafts, with_juliet, "see you"));
  EXPECT_FALSE(logic::keep_draft(drafts, with_juliet, "see you"));
  const auto read = logic::drafts_from(logic::drafts_text(drafts));
  EXPECT_EQ(read, drafts);
  EXPECT_TRUE(logic::keep_draft(drafts, with_juliet, "   "));
  EXPECT_TRUE(drafts.empty());
}

TEST(Links, ReadIntoWhatTheyPointAt) {
  EXPECT_EQ(logic::link_of("https://matrix.to/#/%23ru4:ed25519.uk"),
            std::optional<logic::link_t>(proto::matrix::link::room{"#ru4:ed25519.uk", std::nullopt, {}}));
  EXPECT_EQ(logic::link_of("https://matrix.to/#/!r:x.org/$e?via=x.org&via=y.org"),
            std::optional<logic::link_t>(proto::matrix::link::room{"!r:x.org", "$e", {"x.org", "y.org"}}));
  EXPECT_EQ(logic::link_of("https://matrix.to/#/@me:x.org"), std::optional<logic::link_t>(proto::matrix::link::person{"@me:x.org"}));
  EXPECT_EQ(logic::link_of("matrix:r/room:x.org/e/abc"),
            std::optional<logic::link_t>(proto::matrix::link::room{"#room:x.org", "$abc", {}}));
  EXPECT_EQ(logic::link_of("matrix:u/me:x.org"), std::optional<logic::link_t>(proto::matrix::link::person{"@me:x.org"}));
  EXPECT_EQ(logic::link_of("xmpp:juliet@example.com"),
            std::optional<logic::link_t>(proto::xmpp::link::address{"juliet@example.com"}));
  EXPECT_EQ(logic::link_of("https://example.com/"), std::nullopt);
  EXPECT_EQ(logic::link_of("matrix:x/whatever"), std::nullopt);
}

TEST(Links, IdsOfEveryRoomVersion) {
  EXPECT_TRUE(proto::matrix::id_shaped("#ru4:ed25519.uk"));
  EXPECT_TRUE(proto::matrix::id_shaped("!OgeJ1T_3F4fAL2o-vE2tfsEopmJ3qZm021t1pJ_J82w"));
  EXPECT_FALSE(proto::matrix::id_shaped("!short"));
  EXPECT_FALSE(proto::matrix::id_shaped("@x"));
}

TEST(Links, ARoomNotJoinedIsJoinedThroughAMatrixAccount) {
  model now;
  const account_id me{protocol::matrix{}, "@me:x.org"};
  now.apply(change::connection_changed{me, connection::online{}});
  const auto step = logic::where_to(now, proto::matrix::link::room{"#new:x.org", std::nullopt, {"x.org"}}, std::nullopt);
  EXPECT_EQ(step, logic::link_step_t(logic::link_step::join{me, "#new:x.org", {"x.org"}}));
}

TEST(Messages, AReactionTogglesTheUsersOwn) {
  auto one = said("1", "hi");
  EXPECT_TRUE(logic::reaction_turns_on(one, "👍", "romeo@example.com"));
  one.reactions["👍"].insert("romeo@example.com");
  EXPECT_FALSE(logic::reaction_turns_on(one, "👍", "romeo@example.com"));
  EXPECT_TRUE(logic::reaction_turns_on(one, "❤️", "romeo@example.com"));
}

TEST(Messages, AReplysLineIsOneLineOrWhatItCarries) {
  EXPECT_EQ(logic::reply_line(nullptr, "two\nlines"), "two lines");
  auto picture = said("1", "");
  picture.attachment = attachment{.kind = attachment_kind::image{}, .name = "cat.jpg"};
  EXPECT_EQ(logic::reply_line(&picture, ""), "Photo");
}

TEST(Blurhash, DecodesAndRefusesWhatIsNotOne) {
  // blurha.sh's own example.
  const auto pixels = logic::blurhash_pixels("LEHV6nWB2yk8pyo0adR*.7kCMdnj", 32, 24);
  ASSERT_TRUE(pixels.has_value());
  EXPECT_EQ(pixels->size(), 32u * 24u * 4u);
  EXPECT_EQ((*pixels)[3], 255);
  EXPECT_FALSE(logic::blurhash_pixels("not a hash", 32, 24).has_value());
  EXPECT_FALSE(logic::blurhash_pixels("LEHV6n", 32, 24).has_value());
}

}  // namespace

TEST(Formatting, PreservedEmojiSourcesReplaceRepeatedLabelsInsideFormattedText) {
  const std::string image = R"(<img data-mx-emoticon src="mxc://remote/cat" alt=":cat:" height="32">)";
  const std::vector<mux::logic::html_run> runs{{0, 13, "<strong>", "</strong>"},
      {2, 7, {}, {}, image}, {8, 13, {}, {}, image}};
  EXPECT_EQ(mux::logic::runs_html("a :cat: :cat: z", runs),
      "<strong>a " + image + " " + image + "</strong> z");
}

TEST(Reactions, TypedCustomNamesBecomeMediaKeysAndKeepReadableLabels) {
  const std::vector<mux::emote> emotes{{.shortcode = "neocat", .url = "mxc://room/cat"}};
  for (const std::string text : {":neocat", ":neocat:"}) {
    const auto one = mux::logic::reaction_text_of(text, emotes);
    EXPECT_EQ(one.key, "mxc://room/cat");
    EXPECT_EQ(one.label, ":neocat:");
    EXPECT_TRUE(one.custom);
  }
  const auto mixed = mux::logic::reaction_text_of("hi :neocat: :neocat:!", emotes);
  EXPECT_EQ(mixed.key, "hi mxc://room/cat mxc://room/cat !");
  EXPECT_EQ(mixed.label, "hi :neocat: :neocat:!");
  const auto unknown = mux::logic::reaction_text_of("hi :unknown: 👍", emotes);
  EXPECT_EQ(unknown.key, "hi :unknown: 👍");
  EXPECT_EQ(unknown.label, unknown.key);
  EXPECT_FALSE(unknown.custom);
}

TEST(Reactions, CopiedImageOverridesRoomNamesAndWorksWithoutItsPack) {
  const std::vector<mux::emote> emotes{{.shortcode = "neocat", .url = "mxc://room/different"}};
  const std::vector<mux::logic::reaction_image> copied{{3, 11, "mxc://remote/original", ":neocat:"}};
  for (const auto& available : {emotes, std::vector<mux::emote>{}}) {
    const auto one = mux::logic::reaction_text_of("hi :neocat:!", available, copied);
    EXPECT_EQ(one.key, "hi mxc://remote/original !");
    EXPECT_EQ(one.label, "hi :neocat:!");
    EXPECT_TRUE(one.custom);
  }
}

TEST(Forwarding, KeepsQuotedCaptionLinksAndEmojiInsideForward) {
  const std::string caption = "<blockquote>quoted text</blockquote><p><a href='https://example.org'>link</a>"
                              "<img data-mx-emoticon src='mxc://server/emoji'></p>";
  const auto parsed = mux::logic::unwrap_forward(
      "<P><B>Forwarded from <a class='user' href='https://matrix.to/#/@alice:example.org'>"
      "<span>Alice &amp; Bob</span></a></B></P>\n<blockquote>" + caption + "</blockquote>");
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->origin.from, "@alice:example.org");
  EXPECT_EQ(parsed->origin.name, "Alice & Bob");
  EXPECT_EQ(parsed->html, caption);
}

TEST(Forwarding, PeelsNestedAttributionsWithoutRemovingMessageQuotes) {
  const std::string caption = "<blockquote>real quote</blockquote><a href='https://example.org'>link</a>";
  const auto outer = mux::logic::unwrap_forward(
      "<strong>Forwarded from <a href='https://matrix.to/#/@bob:example.org'>Bob</a></strong><blockquote>"
      "<b>Forwarded from <a href='https://matrix.to/#/@alice:example.org'>Alice</a></b><blockquote>" + caption +
      "</blockquote></blockquote>");
  ASSERT_TRUE(outer.has_value());
  const auto inner = mux::logic::unwrap_forward(outer->html);
  ASSERT_TRUE(inner.has_value());
  EXPECT_EQ(inner->origin.from, "@alice:example.org");
  EXPECT_EQ(inner->html, caption);
  EXPECT_FALSE(mux::logic::unwrap_forward(inner->html).has_value());
}

TEST(Forwarding, PreservesTextOutsideQuoteAndOrdinaryQuotes) {
  EXPECT_FALSE(mux::logic::unwrap_forward("<blockquote>ordinary quote</blockquote>").has_value());
  EXPECT_FALSE(mux::logic::unwrap_forward(
      "<strong>Forwarded from <a href='https://matrix.to/#/@alice:example.org'>Alice</a></strong>"
      "<blockquote>body</blockquote><p>additional message</p>").has_value());
}

TEST(Forwarding, KeepsLongCaptionAfterParserCompaction) {
  const std::string caption = "<blockquote>" + std::string(9000, 'x') + "</blockquote><p>caption</p>";
  const auto parsed = mux::logic::unwrap_forward(
      "<strong>Forwarded from <a href='https://matrix.to/#/@alice:example.org'>Alice</a></strong>"
      "<blockquote>" + caption + "</blockquote>");
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->html, caption);
}

namespace {
using namespace mux;

TEST(Links, XmppRoomAddressesAndJoinUris) {
  using mux::proto::xmpp::room_address;
  EXPECT_EQ(room_address("room@conference.example.org"),
            std::optional(mux::proto::xmpp::link::room{"room@conference.example.org", std::nullopt}));
  EXPECT_EQ(room_address("Room@Conference.Example.ORG"),
            std::optional(mux::proto::xmpp::link::room{"room@conference.example.org", std::nullopt}));
  EXPECT_EQ(logic::link_of("xmpp:room%40conference.example.org?join"),
            std::optional<logic::link_t>(mux::proto::xmpp::link::room{"room@conference.example.org", std::nullopt}));
  EXPECT_FALSE(room_address("room name").has_value());
  EXPECT_FALSE(room_address("@conference.example.org").has_value());
  EXPECT_FALSE(room_address("room@").has_value());
  EXPECT_FALSE(room_address("room@conference.example.org/nick").has_value());
  EXPECT_FALSE(room_address("xmpp:person@example.org?message").has_value());
}

TEST(Links, XmppRoomJoinUsesSelectedAccountAndWaitsForItsOwnRoom) {
  model now;
  const account_id first{protocol::xmpp{}, "first@example.org"};
  const account_id second{protocol::xmpp{}, "second@example.org"};
  const std::string jid = "room@conference.example.org";
  now.apply(change::connection_changed{first, connection::online{}});
  now.apply(change::connection_changed{second, connection::online{}});
  now.apply(change::conversation_updated{.id = {first, jid}, .kind = conversation_kind::group{}});
  const proto::xmpp::link::room selected{jid, second};
  EXPECT_EQ(logic::where_to(now, selected, first),
            logic::link_step_t(logic::link_step::join{second, jid, {}}));
  EXPECT_FALSE(logic::chat_of(now, selected).has_value());
  now.apply(change::conversation_updated{.id = {second, jid}, .kind = conversation_kind::group{}});
  EXPECT_EQ(logic::chat_of(now, selected), std::optional(conversation_id{second, jid}));
  EXPECT_EQ(logic::where_to(now, selected, first),
            logic::link_step_t(logic::link_step::open_chat{{second, jid}, std::nullopt}));
}

}  // namespace

namespace {
TEST(Links, MatrixPendingRoomJoinKeepsItsSelectedAccount) {
  using namespace mux;
  model now;
  const account_id first{protocol::matrix{}, "@first:example.org"};
  const account_id second{protocol::matrix{}, "@second:example.org"};
  now.apply(change::connection_changed{first, connection::online{}});
  now.apply(change::connection_changed{second, connection::online{}});
  now.apply(change::conversation_updated{.id = {first, "!room:example.org"},
      .kind = conversation_kind::group{}, .alias = "#lounge:example.org"});
  const auto link = logic::on_account(proto::matrix::link::room{"#lounge:example.org", std::nullopt, {}}, second);
  EXPECT_FALSE(logic::chat_of(now, link).has_value());
  EXPECT_EQ(logic::where_to(now, link, first),
            logic::link_step_t(logic::link_step::join{second, "#lounge:example.org", {}}));
  now.apply(change::conversation_updated{.id = {second, "!room:example.org"},
      .kind = conversation_kind::group{}, .alias = "#lounge:example.org"});
  EXPECT_EQ(logic::chat_of(now, link), std::optional(conversation_id{second, "!room:example.org"}));
}
}  // namespace

TEST(Messages, SelectionKeepsTimelineOrderForTiedTimestampsAndLocalEchoes) {
  conversation chat;
  const auto make = [](std::string id, int time) {
    message one;
    one.id = std::move(id);
    one.at = std::chrono::sys_time<std::chrono::milliseconds>{std::chrono::milliseconds{time}};
    return one;
  };
  chat.timeline = {make("z-first", 100), make("a-second", 100), make("local", 50)};
  chat.timeline.back().local_order = chat.timeline.front().at;
  chat.quoted.emplace("z-first", make("z-first", 1));
  auto removed = make("removed", 20);
  removed.redacted = true;
  chat.timeline.push_back(removed);
  const std::set<std::string> selected{"a-second", "local", "z-first", "removed", "missing"};
  const auto chosen = logic::selected_messages(chat, selected);
  ASSERT_EQ(chosen.size(), 3u);
  EXPECT_EQ(chosen[0], &chat.timeline[0]);
  EXPECT_EQ(chosen[1], &chat.timeline[1]);
  EXPECT_EQ(chosen[2], &chat.timeline[2]);
}

TEST(Messages, SelectionKeepsThreadOrderForTiedTimestamps) {
  conversation chat;
  message first, second;
  first.id = "z-first";
  second.id = "a-second";
  // A thread's answers, held by the threads plugin's part of the chat.
  auto& answers = std::get<plugins::threads::chat_part<message>>(chat.plugins).answers;
  answers["root"] = {first, second};
  const std::vector<std::string> selected{second.id, first.id};
  const auto chosen = logic::selected_messages(chat, selected);
  ASSERT_EQ(chosen.size(), 2u);
  EXPECT_EQ(chosen[0], &answers.at("root")[0]);
  EXPECT_EQ(chosen[1], &answers.at("root")[1]);
}

TEST(Messages, ForwardUsesTheCurrentEditedBodyAndOriginalEventId) {
  message one;
  one.id = "$original";
  one.body = {"Before", "<b>Before</b>"};
  EXPECT_FALSE(logic::forward_source_of(one).replacement);
  one.versions.push_back({.body = one.body, .event = one.id});
  one.edited = true;
  one.latest_edit_event = "$edit";
  one.body = {"After", "<i>After</i>"};
  const auto source = logic::forward_source_of(one);
  EXPECT_EQ(source.event, "$original");
  ASSERT_TRUE(source.replacement);
  EXPECT_EQ(*source.replacement, one.body);
  one.body = {"Plain edit", {}};
  const auto plain = logic::forward_source_of(one);
  ASSERT_TRUE(plain.replacement);
  EXPECT_EQ(plain.replacement->plain, "Plain edit");
  EXPECT_FALSE(plain.replacement->html);
  EXPECT_EQ(source.replacement->plain, "After");
}

// Whether unverified sessions are written to, as each level says it: the
// nearest that does -- a room, its space, the account, the program.
TEST(Encryption, UnverifiedSessionsAreWrittenToAsTheNearestLevelSays) {
  namespace e = mux::plugins::encryption;
  const mux::account_id me{mux::protocol::matrix{}, "@a:x.org"}, other{mux::protocol::matrix{}, "@b:x.org"};
  const mux::conversation_id space{me, "!space:x"}, inside{me, "!inside:x"}, strict{me, "!strict:x"}, theirs{other, "!inside:x"};
  const std::map<mux::conversation_id, mux::conversation_id> above{{inside, space}, {strict, space}};
  mux::level_choices<e::choices> mine;
  const auto say = [](e::key_readers_t one) { return e::choices{.readers = one}; };
  const e::key_readers_t ask = e::key_readers::ask{}, never = e::key_readers::never{}, always = e::key_readers::always{};
  // Said nowhere: asked.
  EXPECT_EQ(e::chosen_for(mine, above, me), (e::chosen_readers{.otherwise = ask}));
  mine.every.fValue.choices = say(never);
  EXPECT_EQ(e::chosen_for(mine, above, me).otherwise, never);
  mine.accounts.put(me.address, {say(ask)});
  EXPECT_EQ(e::chosen_for(mine, above, me).otherwise, ask);
  EXPECT_EQ(e::chosen_for(mine, above, other).otherwise, never);
  mine.chats.put(space, {say(always)});
  mine.chats.put(strict, {say(never)});
  mine.chats.put(theirs, {});
  const auto now = e::chosen_for(mine, above, me);
  EXPECT_EQ(now.rooms.at(inside.id), always);
  EXPECT_EQ(now.rooms.at(strict.id), never);
  EXPECT_EQ(now.rooms.size(), 3u);
  EXPECT_TRUE(e::chosen_for(mine, above, other).rooms.empty());
}
