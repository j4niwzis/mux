// SPDX-License-Identifier: AGPL-3.0-only
// mux.core's model: changes applied as the protocols say them.
import std;
import mux.core;
import mux.plugin.receipts.model;
import mux.plugin.receipts.changes;
import mux.plugin.typing.model;
import mux.plugin.typing.changes;
import mux.plugin.pins.model;
import mux.plugin.pins.changes;
import mux.plugin.threads.model;
import gtest;

#include "gtest/gtest-macros.h"

namespace {

using namespace mux;

const account_id romeo{protocol::xmpp{}, "romeo@example.net"};
const conversation_id with_juliet{romeo, "juliet@example.com"};

message said(std::string id, std::string text, bool outgoing = false) {
  return message{.in = with_juliet,
                 .id = std::move(id),
                 .sender = outgoing ? romeo.address : with_juliet.id,
                 .body = {std::move(text), std::nullopt},
                 .outgoing = outgoing};
}

TEST(Model, TrimmingInactiveHistoryReleasesItsCapacity) {
  model kept;
  for (int i = 0; i < 100; ++i) {
    auto one = said(std::to_string(i), "message");
    one.at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::milliseconds(i));
    kept.apply(change::message_added{std::move(one)});
  }
  kept.trim(1, with_juliet);
  ASSERT_EQ(kept.find(with_juliet)->timeline.size(), 100u);
  kept.trim(1, std::nullopt);
  const auto* chat = kept.find(with_juliet);
  ASSERT_NE(chat, nullptr);
  ASSERT_EQ(chat->timeline.size(), 1u);
  EXPECT_LE(chat->timeline.capacity(), 1u);
  EXPECT_EQ(chat->timeline.back().id, "99");
  EXPECT_FALSE(chat->detached);
  EXPECT_EQ(chat->history_from, "");
}

TEST(Model, PackMetadataSharesStorageAndRetainsOldRevisions) {
  model kept;
  emote_list images{{.shortcode = "party", .url = "mxc://example/party", .body = "Party"}};
  const conversation_id other{romeo, "other@example.net"};
  kept.apply(change::conversation_updated{.id = with_juliet, .emotes = images, .stickers = images});
  kept.apply(change::conversation_updated{.id = other, .emotes = images});
  ASSERT_NE(kept.find(with_juliet), nullptr);
  ASSERT_NE(kept.find(other), nullptr);
  EXPECT_EQ(kept.find(with_juliet)->emotes.data(), images.data());
  EXPECT_EQ(kept.find(with_juliet)->stickers.data(), images.data());
  EXPECT_EQ(kept.find(other)->emotes.data(), images.data());
  emote_list picker = kept.find(with_juliet)->emotes;
  kept.apply(change::conversation_updated{.id = with_juliet,
      .emotes = {{.shortcode = "new", .url = "mxc://example/new"}}});
  images = {};
  EXPECT_EQ(picker.front().shortcode, "party");
  EXPECT_EQ(kept.find(other)->emotes.data(), picker.data());
  EXPECT_EQ(kept.find(with_juliet)->emotes.front().shortcode, "new");
  EXPECT_NE(kept.find(with_juliet)->emotes.data(), picker.data());
}

TEST(Model, SavedReadMarkerSurvivesOlderAndUnknownReceipts) {
  model kept;
  kept.apply(change::conversation_updated{.id = with_juliet});
  kept.apply(change::message_added{said("old", "older")});
  kept.apply(change::message_added{said("new", "newer")});
  kept.read_up_to(with_juliet, "new");
  kept.apply(change::read_marker{with_juliet, "old"});
  EXPECT_EQ(kept.find(with_juliet)->read_up_to, std::optional<std::string>("new"));
  kept.read_up_to(with_juliet, "outside-window");
  kept.apply(change::read_marker{with_juliet, "old"});
  EXPECT_EQ(kept.find(with_juliet)->read_up_to, std::optional<std::string>("outside-window"));
  kept.read_up_to(with_juliet, "old");
  kept.apply(change::read_marker{with_juliet, "new"});
  EXPECT_EQ(kept.find(with_juliet)->read_up_to, std::optional<std::string>("new"));
}

// Who is typing in a chat: the typing plugin's part of it.
const std::vector<std::string>& typers(const model& kept) {
  return std::get<plugins::typing::chat_part<message>>(kept.find(with_juliet)->plugins).who;
}

TEST(Model, TypingIsThePluginsPartAndAnEmptyUpdateEndsIt) {
  model kept;
  kept.apply(plugins::typing::typing_now{with_juliet, {"juliet@example.com"}});
  EXPECT_EQ(typers(kept), (std::vector<std::string>{"juliet@example.com"}));
  kept.apply(plugins::typing::typing_now{with_juliet, {}});
  EXPECT_TRUE(typers(kept).empty());
}

TEST(Model, LiveMessageEndsItsSendersTypingButHistoryDoesNot) {
  model kept;
  kept.apply(plugins::typing::typing_now{with_juliet, {"juliet@example.com", "nurse@example.com"}});
  kept.apply(change::message_added{said("old", "history"), placement::at_start{}});
  EXPECT_EQ(typers(kept).size(), 2u);
  kept.apply(change::message_added{said("new", "finished typing")});
  EXPECT_EQ(typers(kept), (std::vector<std::string>{"nurse@example.com"}));
}

TEST(Model, PinsAreThePluginsPartAndHeldOnTo) {
  model kept;
  EXPECT_FALSE(std::get<plugins::pins::chat_part<message>>(conversation{}.plugins).pinned.has_value());
  kept.apply(plugins::pins::pinned_now{with_juliet, {"$a", "$b"}});
  const conversation& chat = *kept.find(with_juliet);
  EXPECT_EQ(plugins::pins::pinned_of(chat), (std::vector<std::string>{"$a", "$b"}));
  EXPECT_TRUE(parts_hold(chat, "$b"));
  EXPECT_FALSE(parts_hold(chat, "$c"));
  std::vector<std::string> held;
  each_held_id(chat, [&](const std::string& id) { held.push_back(id); });
  EXPECT_EQ(held, (std::vector<std::string>{"$a", "$b"}));
}

TEST(Model, OneWhoLeftTypesNoMore) {
  model kept;
  kept.apply(change::members_changed{with_juliet, {{"juliet@example.com", "Juliet", std::nullopt}, {"nurse@example.com", "Nurse", std::nullopt}}});
  kept.apply(plugins::typing::typing_now{with_juliet, {"juliet@example.com", "nurse@example.com", "romeo@example.com"}});
  kept.apply(change::members_changed{with_juliet, {{"juliet@example.com", "Juliet", std::nullopt}}});
  EXPECT_EQ(typers(kept), (std::vector<std::string>{"juliet@example.com", "romeo@example.com"}));
}

TEST(Model, LateHistoryAndTimestampCorrectionsKeepChronologicalOrder) {
  model kept;
  const auto timed = [](std::string id, int minutes) {
    auto one = said(std::move(id), "text");
    one.at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::minutes(minutes));
    return one;
  };
  kept.apply(change::message_added{timed("0037", 37)});
  kept.apply(change::message_added{timed("0008", 8), placement::in_window{}});
  kept.apply(change::message_added{timed("0038", 38)});
  auto timeline = kept.find(with_juliet)->timeline;
  ASSERT_EQ(timeline.size(), 3u);
  EXPECT_EQ(timeline[0].id, "0008");
  EXPECT_EQ(timeline[1].id, "0037");
  EXPECT_EQ(timeline[2].id, "0038");
  // A live event a minute behind stands where it came, at the end -- the
  // server's order, not its sender's clock -- and does not break subsequent
  // history insertion.
  const auto placed = [](const message& one) { return one.local_order.value_or(one.at); };
  kept.apply(change::message_added{timed("0036", 36)});
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().id, "0036");
  kept.apply(change::message_added{timed("0035", 35), placement::at_start{}});
  EXPECT_TRUE(std::ranges::is_sorted(kept.find(with_juliet)->timeline, {}, placed));
  // Come live again with another time, it stands where it was; read again
  // from the history with it, it goes where that says.
  kept.apply(change::message_added{timed("0037", 7)});
  EXPECT_EQ(kept.find(with_juliet)->timeline.front().id, "0008");
  kept.apply(change::message_added{timed("0037", 7), placement::in_window{}});
  EXPECT_EQ(kept.find(with_juliet)->timeline.front().id, "0037");
  EXPECT_TRUE(std::ranges::is_sorted(kept.find(with_juliet)->timeline, {}, placed));
}

// A page of history told newest first, two of its messages of one second:
// in the order they were said, and before what is there of that second.
TEST(Model, AHistoryPagesMessagesOfOneSecondKeepTheirOrder) {
  model kept;
  kept.apply(change::message_added{said("3", "three")});
  kept.apply(change::message_added{said("2", "two"), placement::at_start{}});
  kept.apply(change::message_added{said("1", "one"), placement::at_start{}});
  const auto& timeline = kept.find(with_juliet)->timeline;
  ASSERT_EQ(timeline.size(), 3u);
  EXPECT_EQ(timeline[0].id, "1");
  EXPECT_EQ(timeline[1].id, "2");
  EXPECT_EQ(timeline[2].id, "3");
}

// One's own message, sent after what is shown, stays after it whatever the
// server's clock says of it.
TEST(Model, AConfirmedEchoStaysWhereItWasSent) {
  model kept;
  auto recent = said("recent", "received");
  recent.at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::minutes(37));
  kept.apply(change::message_added{recent});
  auto echo = said("echo", "local", true);
  echo.delivery = delivery::sending{};
  echo.at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::minutes(38));
  kept.apply(change::message_added{echo});
  echo.delivery = delivery::sent{};
  echo.at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::minutes(8));
  kept.apply(change::message_added{echo});
  EXPECT_EQ(kept.find(with_juliet)->timeline.front().id, "recent");
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().id, "echo");
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().at, echo.at);
}

TEST(Model, AcknowledgementKeepsLocalPositionUntilServerEcho) {
  model kept;
  auto received = said("recent", "received");
  received.at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::minutes(37));
  kept.apply(change::message_added{received});
  auto local = said("txn", "sent with a slow local clock", true);
  local.delivery = delivery::sending{};
  local.at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::minutes(8));
  kept.apply(change::message_added{local});
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().id, "txn");
  kept.apply(change::message_acknowledged{with_juliet, "txn", "confirmed"});
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().id, "confirmed");
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().at, local.at);
  kept.apply(change::delivery_changed{with_juliet, "confirmed", delivery::delivered{}});
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().id, "confirmed");
  auto history = received;
  history.id = "history";
  history.at -= std::chrono::minutes(1);
  kept.apply(change::message_added{history, placement::at_start{}});
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().id, "confirmed");
  local.id = "confirmed";
  local.delivery = delivery::sent{};
  local.at = received.at + std::chrono::seconds(1);
  kept.apply(change::message_added{local});
  EXPECT_EQ(kept.find(with_juliet)->timeline.back().id, "confirmed");
  EXPECT_TRUE(std::ranges::is_sorted(kept.find(with_juliet)->timeline, {}, &message::at));
}

TEST(Model, LocalMessagesKeepSendOrderAcrossReversedAcknowledgements) {
  for (bool threaded : {false, true}) {
    model kept;
    auto recent = said("recent", "received");
    recent.at = std::chrono::sys_time<std::chrono::milliseconds>(std::chrono::minutes(37));
    // A thread's answers: the threads plugin's part of a message says its
    // root, and its part of the chat holds them by it.
    if (threaded) std::get<plugins::threads::message_part>(recent.plugins).root = "root";
    kept.apply(change::message_added{recent});
    auto first = said("first", "first", true);
    first.at = recent.at - std::chrono::minutes(1);
    first.delivery = delivery::sending{};
    std::get<plugins::threads::message_part>(first.plugins).root =
        std::get<plugins::threads::message_part>(recent.plugins).root;
    auto second = first;
    second.id = "second";
    second.at -= std::chrono::seconds(1);
    kept.apply(change::message_added{first});
    kept.apply(change::message_added{second});
    kept.apply(change::message_acknowledged{with_juliet, "second", "second-sent"});
    kept.apply(change::delivery_changed{with_juliet, "first", delivery::failed{}});
    const auto* chat = kept.find(with_juliet);
    const auto& rows =
        threaded ? std::get<plugins::threads::chat_part<message>>(chat->plugins).answers.at("root") : chat->timeline;
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0].id, "recent");
    EXPECT_EQ(rows[1].id, "first");
    EXPECT_EQ(rows[2].id, "second-sent");
  }
}

TEST(Model, Conversation) {
  model kept;
  kept.apply(change::connection_changed{romeo, connection::online{}});
  kept.apply(change::conversation_updated{.id = with_juliet, .name = "Juliet", .unread = 2});
  kept.apply(change::presence_changed{romeo, "juliet@example.com", {availability::away{}, "on the balcony"}});
  ASSERT_TRUE(kept.accounts().contains(romeo));
  const account& got = kept.accounts().at(romeo);
  EXPECT_EQ(got.state, connection_t{connection::online{}});
  EXPECT_EQ(got.presences.at("juliet@example.com").status, "on the balcony");
  const conversation* one = kept.find(with_juliet);
  ASSERT_NE(one, nullptr);
  EXPECT_EQ(one->name, "Juliet");
  EXPECT_EQ(one->unread, 2);
}

TEST(Model, ProfilesKeepDetailsAcrossBasicRefreshesAndReportSaveResults) {
  model kept;
  const profile_details details{.banner = "mxc://example/banner",
      .pronouns = {{"en", "she/her"}}, .biography = {"Biography", "<b>Biography</b>"}};
  kept.apply(change::profile_found{romeo, with_juliet.id, "Juliet", "mxc://example/avatar", details});
  kept.apply(change::profile_found{romeo, with_juliet.id, "New name", "mxc://example/avatar"});
  const auto& profile = kept.accounts().at(romeo).profiles.at(with_juliet.id);
  EXPECT_EQ(profile.name, "New name");
  EXPECT_EQ(profile.details, details);
  kept.apply(change::profile_saved{romeo, "Refused"});
  EXPECT_EQ(kept.accounts().at(romeo).profile_result, 1u);
  EXPECT_EQ(kept.accounts().at(romeo).profile_error, "Refused");
  kept.apply(change::profile_saved{romeo, {}});
  EXPECT_EQ(kept.accounts().at(romeo).profile_result, 2u);
  EXPECT_FALSE(kept.accounts().at(romeo).profile_error);
  kept.apply(change::profile_found{romeo, with_juliet.id, "New name", {}, profile_details{}});
  EXPECT_FALSE(kept.accounts().at(romeo).profiles.at(with_juliet.id).details.banner);
}

// A page of history asked for the chat as it was, come after a window was
// put in its place: not taken -- its messages over the window's top, a gap
// hidden under them, and its position over the window's own. One asked for
// the window is.
TEST(Model, APageAskedBeforeAWindowOpenedIsNotTakenIntoIt) {
  model kept;
  kept.apply(change::message_added{said("1", "hello")});
  const std::uint64_t asked_before = kept.window_generation(with_juliet) + 1;
  kept.apply(change::window_opened{with_juliet, std::string("back"), std::string("forward")});
  kept.apply(change::message_added{said("a", "around the jump"), placement::in_window{}});
  // The page asked before the window, come now.
  kept.apply(change::message_added{said("old", "older, from before"), placement::at_start{asked_before}});
  kept.apply(change::history_position{with_juliet, std::string("stale"), asked_before});
  const conversation* one = kept.find(with_juliet);
  ASSERT_NE(one, nullptr);
  ASSERT_EQ(one->timeline.size(), 1u);
  EXPECT_EQ(one->timeline[0].id, "a");
  EXPECT_EQ(one->history_from, std::optional<std::string>("back"));
  // A page asked for the window: taken.
  const std::uint64_t asked_now = kept.window_generation(with_juliet) + 1;
  kept.apply(change::message_added{said("z", "older than the window"), placement::at_start{asked_now}});
  kept.apply(change::history_position{with_juliet, std::string("further"), asked_now});
  one = kept.find(with_juliet);
  ASSERT_EQ(one->timeline.size(), 2u);
  EXPECT_EQ(one->history_from, std::optional<std::string>("further"));
}

// Who is typing shows in the chat's head, on no message's row: the chat's
// timeline_revision -- what the window of messages is made again by -- not
// moved by it; a message come moves it.
TEST(Model, TypingDoesNotMoveTheTimelinesRevisionAMessageDoes) {
  model kept;
  kept.apply(change::message_added{said("1", "hello")});
  const auto at = [&] { return kept.find(with_juliet)->timeline_revision; };
  const std::uint64_t before = at();
  kept.apply(plugins::typing::typing_now{with_juliet, {with_juliet.id}});
  kept.apply(plugins::typing::typing_now{with_juliet, {}});
  EXPECT_EQ(at(), before);
  kept.apply(change::message_added{said("2", "there")});
  EXPECT_GT(at(), before);
}

// A sync sends a room again as it is: the chat not touched by it (its
// revisions not moved, nothing made again); one that says something new is.
TEST(Model, AChatUpdateThatSaysNothingNewLeavesTheChatAlone) {
  model kept;
  kept.apply(change::conversation_updated{.id = with_juliet, .name = "Juliet"});
  const auto at = [&] { return kept.find(with_juliet)->timeline_revision; };
  const std::uint64_t first = at();
  kept.apply(change::conversation_updated{.id = with_juliet, .name = "Juliet"});
  EXPECT_EQ(at(), first);
  kept.apply(change::conversation_updated{.id = with_juliet, .name = "Juliet Capulet"});
  EXPECT_GT(at(), first);
  EXPECT_EQ(kept.find(with_juliet)->name, "Juliet Capulet");
}

// A read position not past the one kept -- the same receipt again, or an
// older one -- leaves the chat alone; one past it moves it on.
TEST(Model, AReadPositionNotPastTheOneKeptLeavesTheChatAlone) {
  model kept;
  kept.apply(change::message_added{said("1", "one")});
  kept.apply(change::message_added{said("2", "two")});
  kept.apply(change::read_marker{with_juliet, "2"});
  const auto at = [&] { return kept.find(with_juliet)->timeline_revision; };
  const std::uint64_t read = at();
  kept.apply(change::read_marker{with_juliet, "2"});
  kept.apply(change::read_marker{with_juliet, "1"});
  EXPECT_EQ(at(), read);
  EXPECT_EQ(kept.find(with_juliet)->read_up_to, std::optional<std::string>("2"));
  kept.apply(change::message_added{said("3", "three")});
  kept.apply(change::read_marker{with_juliet, "3"});
  EXPECT_EQ(kept.find(with_juliet)->read_up_to, std::optional<std::string>("3"));
}

// A room's members sent again as they are leave the chat alone (its
// members' revision not moved, its rows not made again); a change moves it.
TEST(Model, TheSameMembersAgainLeaveTheChatAlone) {
  model kept;
  const std::vector<member> two{member{.id = romeo.address}, member{.id = with_juliet.id}};
  kept.apply(change::members_changed{.in = with_juliet, .members = two});
  const auto members_at = [&] { return kept.find(with_juliet)->members_revision; };
  const std::uint64_t first = members_at();
  kept.apply(change::members_changed{.in = with_juliet, .members = two});
  EXPECT_EQ(members_at(), first);
  kept.apply(change::members_changed{.in = with_juliet, .members = {member{.id = romeo.address}}});
  EXPECT_GT(members_at(), first);
}

// The same reaction again, or a delivery state already held, leave the
// chat alone; a reaction that is new goes on its message.
TEST(Model, AReactionOrADeliveryAlreadyHeldLeavesTheChatAlone) {
  model kept;
  kept.apply(change::message_added{said("1", "hello")});
  kept.apply(change::reaction_changed{.in = with_juliet, .id = "1", .key = "+1", .who = romeo.address, .added = true});
  const auto at = [&] { return kept.find(with_juliet)->timeline_revision; };
  const std::uint64_t reacted = at();
  kept.apply(change::reaction_changed{.in = with_juliet, .id = "1", .key = "+1", .who = romeo.address, .added = true});
  kept.apply(change::delivery_changed{.in = with_juliet, .id = "1", .now = kept.find(with_juliet)->timeline.front().delivery});
  EXPECT_EQ(at(), reacted);
  kept.apply(change::reaction_changed{.in = with_juliet, .id = "1", .key = "heart", .who = romeo.address, .added = true});
  EXPECT_GT(at(), reacted);
  EXPECT_TRUE(kept.find(with_juliet)->timeline.front().reactions.contains("heart"));
}

// A window of history opened away from the newest: what is live comes
// only as the latest, until paging forward meets the newest.
TEST(Model, AWindowAwayFromTheNewest) {
  model kept;
  kept.apply(change::message_added{said("1", "hello")});
  kept.apply(change::window_opened{with_juliet, std::string("back"), std::string("forward")});
  kept.apply(change::message_added{said("a", "long ago"), placement::in_window{}});
  kept.apply(change::message_added{said("b", "live, meanwhile")});
  const conversation* one = kept.find(with_juliet);
  ASSERT_NE(one, nullptr);
  EXPECT_TRUE(one->detached);
  ASSERT_EQ(one->timeline.size(), 1u);
  EXPECT_EQ(one->timeline[0].id, "a");
  ASSERT_NE(newest(*one), nullptr);
  EXPECT_EQ(newest(*one)->id, "b");
  // Paged forward to the newest: live again, what comes goes in.
  kept.apply(change::message_added{said("b", "live, meanwhile"), placement::in_window{}});
  kept.apply(change::window_extended{with_juliet, std::nullopt});
  kept.apply(change::message_added{said("c", "now")});
  one = kept.find(with_juliet);
  EXPECT_FALSE(one->detached);
  ASSERT_EQ(one->timeline.size(), 3u);
  EXPECT_EQ(one->timeline.back().id, "c");
}

TEST(Model, Messages) {
  model kept;
  kept.apply(change::message_added{said("1", "hello")});
  kept.apply(change::message_added{said("2", "hi", true)});
  // History goes before what is there.
  kept.apply(change::message_added{said("0", "earlier"), placement::at_start{}});
  // The echo of one sent replaces it rather than adding a second.
  auto echo = said("2", "hi", true);
  echo.delivery = delivery::delivered{};
  kept.apply(change::message_added{echo});
  const conversation* one = kept.find(with_juliet);
  ASSERT_NE(one, nullptr);
  ASSERT_EQ(one->timeline.size(), 3u);
  EXPECT_EQ(one->timeline[0].id, "0");
  EXPECT_EQ(one->timeline[2].delivery, delivery_t{delivery::delivered{}});

  kept.apply(change::message_edited{with_juliet, "1", {"hello there", std::nullopt}});
  kept.apply(change::reaction_changed{with_juliet, "1", "❤", "romeo@example.net", true});
  kept.apply(change::reaction_changed{with_juliet, "1", "❤", "juliet@example.com", true});
  kept.apply(change::reaction_changed{with_juliet, "1", "❤", "romeo@example.net", false});
  one = kept.find(with_juliet);
  EXPECT_EQ(one->timeline[1].body.plain, "hello there");
  EXPECT_TRUE(one->timeline[1].edited);
  EXPECT_EQ(one->timeline[1].reactions.at("❤"), (std::set<std::string>{"juliet@example.com"}));

  // Deleted, where deleted messages are kept: in its place, all it said
  // kept, marked.
  kept.show_deleted = true;
  kept.apply(change::message_redacted{with_juliet, "1"});
  one = kept.find(with_juliet);
  EXPECT_TRUE(one->timeline[1].redacted);
  EXPECT_EQ(one->timeline[1].body.plain, "hello there");

  kept.apply(change::delivery_changed{with_juliet, "2", delivery::read{}});
  kept.apply(plugins::typing::typing_now{with_juliet, {"juliet@example.com"}});
  kept.apply(change::history_position{with_juliet, "mam-17"});
  one = kept.find(with_juliet);
  EXPECT_EQ(one->timeline[2].delivery, delivery_t{delivery::read{}});
  EXPECT_EQ(typers(kept), (std::vector<std::string>{"juliet@example.com"}));
  EXPECT_EQ(one->history_from, "mam-17");

  kept.apply(change::members_changed{with_juliet, {{"juliet@example.com", "Juliet", "owner"}, {"nurse@example.com", "Nurse", std::nullopt}}});
  one = kept.find(with_juliet);
  ASSERT_EQ(one->members.size(), 2u);
  EXPECT_EQ(one->members[0].role, "owner");
  EXPECT_EQ(one->members[1].name, "Nurse");
}

// The server's emptied copy of a message held whole, come again -- a page
// back, the sync at a start: the whole one marked deleted, all it said kept.
TEST(Model, AnEmptiedCopyMarksTheWholeMessageDeleted) {
  model kept;
  kept.show_deleted = true;
  const conversation_id in{account_id{protocol::xmpp{}, "romeo@example.net"}, "juliet@example.com"};
  kept.apply(change::message_added{message{.in = in, .id = "1", .body = {"hi", std::nullopt}}});
  kept.apply(change::message_added{message{.in = in, .id = "1", .redacted = true}});
  const conversation* one = kept.find(in);
  ASSERT_EQ(one->timeline.size(), 1u);
  EXPECT_TRUE(one->timeline[0].redacted);
  EXPECT_EQ(one->timeline[0].body.plain, "hi");
}

// Deleted, where deleted messages are kept: whole whoever deleted it --
// its own sender too -- but the user; what the user deleted is gone from it.
TEST(Model, OnlyWhatTheUserDeletedIsEmptied) {
  model kept;
  kept.show_deleted = true;
  const conversation_id in{account_id{protocol::xmpp{}, "romeo@example.net"}, "juliet@example.com"};
  kept.apply(change::message_added{message{.in = in, .id = "1", .sender = "juliet@example.com", .body = {"hi", std::nullopt}}});
  kept.apply(change::message_added{message{.in = in, .id = "2", .sender = "juliet@example.com", .body = {"there", std::nullopt}}});
  kept.apply(change::message_redacted{in, "1", "juliet@example.com"});
  kept.apply(change::message_redacted{in, "2", "romeo@example.net"});
  const conversation* one = kept.find(in);
  ASSERT_EQ(one->timeline.size(), 2u);
  EXPECT_TRUE(one->timeline[0].redacted);
  EXPECT_EQ(one->timeline[0].body.plain, "hi");
  EXPECT_TRUE(one->timeline[1].redacted);
  EXPECT_TRUE(one->timeline[1].body.plain.empty());
}

// Deleted, where deleted messages are not kept: gone from the chat; and a
// deleted one read back from the disk is not put back.
TEST(Model, ADeletedMessageGoesWhereNotKept) {
  model kept;
  const conversation_id in{account_id{protocol::xmpp{}, "romeo@example.net"}, "juliet@example.com"};
  message first{.in = in, .id = "1", .body = {"hi", std::nullopt}};
  message second{.in = in, .id = "2", .body = {"there", std::nullopt}};
  kept.apply(change::message_added{first});
  kept.apply(change::message_added{second});
  kept.apply(change::message_redacted{in, "1"});
  const conversation* one = kept.find(in);
  ASSERT_EQ(one->timeline.size(), 1u);
  EXPECT_EQ(one->timeline[0].id, "2");
  message back = first;
  back.redacted = true;
  kept.apply(change::message_added{back});
  EXPECT_EQ(kept.find(in)->timeline.size(), 1u);
}

TEST(Model, Acknowledged) {
  model kept;
  kept.apply(change::message_added{said("txn1", "sent from here", true)});
  kept.apply(change::message_acknowledged{with_juliet, "txn1", "$event1"});
  ASSERT_EQ(kept.find(with_juliet)->timeline.size(), 1u);
  EXPECT_EQ(kept.find(with_juliet)->timeline[0].id, "$event1");
  EXPECT_EQ(kept.find(with_juliet)->timeline[0].delivery, delivery_t{delivery::sent{}});
  // The echo first, then the answer: one message, not two.
  kept.apply(change::message_added{said("txn2", "again", true)});
  kept.apply(change::message_added{said("$event2", "again", true)});
  kept.apply(change::message_acknowledged{with_juliet, "txn2", "$event2"});
  EXPECT_EQ(kept.find(with_juliet)->timeline.size(), 2u);
  EXPECT_EQ(kept.find(with_juliet)->timeline[1].id, "$event2");
}

TEST(Mailbox, CrossesThreads) {
  std::atomic<int> notified = 0;
  mailbox box([&] { ++notified; });
  std::thread network([&] {
    for (int i = 0; i < 100; ++i)
      box.push(change::history_position{with_juliet, std::nullopt});
  });
  network.join();
  EXPECT_EQ(box.take().size(), 100u);
  EXPECT_TRUE(box.take().empty());
  EXPECT_EQ(notified.load(), 100);
}

}  // namespace

TEST(Model, DirectMessageReceiptsNeverMoveBackOrLoseTheirTimestamp) {
  model kept;
  kept.apply(change::conversation_updated{.id = with_juliet});
  kept.apply(change::message_added{said("old", "older")});
  kept.apply(change::message_added{said("new", "newer")});
  const auto time = [](int ms) { return std::chrono::sys_time<std::chrono::milliseconds>{std::chrono::milliseconds{ms}}; };
  // Others' receipts: the receipts plugin's part of the chat, by its change.
  using receipts_read = plugins::receipts::read;
  const auto part = [&] { return std::get<plugins::receipts::chat_part<message>>(kept.find(with_juliet)->plugins); };
  kept.apply(receipts_read{with_juliet, {{with_juliet.id, "new"}}, {{with_juliet.id, time(200)}}});
  kept.apply(receipts_read{with_juliet, {{with_juliet.id, "old"}}, {{with_juliet.id, time(100)}}});
  EXPECT_EQ(part().read_by.at(with_juliet.id), "new");
  EXPECT_EQ(part().times.at(with_juliet.id), time(200));
  kept.apply(receipts_read{with_juliet, {{with_juliet.id, "outside-window"}}, {{with_juliet.id, time(300)}}});
  kept.apply(receipts_read{with_juliet, {{with_juliet.id, "new"}}, {{with_juliet.id, time(200)}}});
  EXPECT_EQ(part().read_by.at(with_juliet.id), "outside-window");
  EXPECT_EQ(part().times.at(with_juliet.id), time(300));
}

TEST(Model, ReactionsOnAsideEventsDrainAndSurviveTimelinePromotion) {
  model kept;
  kept.apply(change::reaction_changed{with_juliet, "$reaction", "👍", romeo.address, true, "$nested"});
  auto event = said("$reaction", "reaction");
  kept.apply(change::message_added{event, placement::aside{}});
  ASSERT_TRUE(kept.find(with_juliet)->quoted.at("$reaction").reactions.contains("👍"));
  kept.apply(change::message_added{event});
  ASSERT_EQ(kept.find(with_juliet)->timeline.size(), 1u);
  EXPECT_TRUE(kept.find(with_juliet)->timeline[0].reactions.contains("👍"));
  kept.apply(change::reaction_changed{with_juliet, "$reaction", "👍", romeo.address, false});
  EXPECT_TRUE(kept.find(with_juliet)->timeline[0].reactions.empty());
}
TEST(Model, EachEditVersionRetainsTheEventThatWroteIt) {
  model kept;
  kept.apply(change::message_added{said("$original", "first")});
  kept.apply(change::message_edited{with_juliet, "$original", {"second", std::nullopt}, std::nullopt, false, {}, "$edit1"});
  kept.apply(change::message_edited{with_juliet, "$original", {"third", std::nullopt}, std::nullopt, false, {}, "$edit2"});
  const auto& message = kept.find(with_juliet)->timeline.front();
  ASSERT_EQ(message.versions.size(), 2u);
  EXPECT_EQ(message.versions[0].event, "$original");
  EXPECT_EQ(message.versions[1].event, "$edit1");
  EXPECT_EQ(message.latest_edit_event, "$edit2");
}

// A reaction some clients put on the edit, not on what it edited: its mark
// is on the message the edit wrote -- the one the timeline shows -- whether
// the edit was known before the mark came or only after.
TEST(Model, AReactionOnAnEditMarksTheMessageItEdited) {
  model kept;
  kept.apply(change::message_added{said("$original", "first", true)});
  kept.apply(change::message_edited{with_juliet, "$original", {"second", std::nullopt}, std::nullopt, false, {}, "$edit1"});
  kept.apply(change::reacted_to_mine{with_juliet, "$reaction1", "$edit1", {}});
  ASSERT_EQ(kept.find(with_juliet)->unread_reactions.size(), 1u);
  EXPECT_EQ(kept.find(with_juliet)->unread_reactions[0].target, "$original");
  // A mark on an edit not known yet: moved once the edit comes.
  kept.apply(change::reacted_to_mine{with_juliet, "$reaction2", "$edit2", {}});
  EXPECT_EQ(kept.find(with_juliet)->unread_reactions[1].target, "$edit2");
  kept.apply(change::message_edited{with_juliet, "$original", {"third", std::nullopt}, std::nullopt, false, {}, "$edit2"});
  EXPECT_EQ(kept.find(with_juliet)->unread_reactions[1].target, "$original");
  // What an edit wrote, found by its event.
  EXPECT_EQ(edited_by(*kept.find(with_juliet), "$edit1"), &kept.find(with_juliet)->timeline.front());
  EXPECT_EQ(edited_by(*kept.find(with_juliet), "$unknown"), nullptr);
}

TEST(Model, OptimisticEditEchoAssignsItsIdWithoutInventingAnotherVersion) {
  model kept;
  kept.apply(change::message_added{said("$original", "first")});
  kept.apply(change::message_edited{with_juliet, "$original", {"second", std::nullopt}});
  kept.apply(change::message_edited{with_juliet, "$original", {"second", std::nullopt}, std::nullopt, false, {}, "$edit1"});
  ASSERT_EQ(kept.find(with_juliet)->timeline.front().versions.size(), 1u);
  EXPECT_EQ(kept.find(with_juliet)->timeline.front().latest_edit_event, "$edit1");
  kept.apply(change::message_edited{with_juliet, "$original", {"second", std::nullopt}, std::nullopt, false, {}, "$edit2"});
  const auto& latest = kept.find(with_juliet)->timeline.front();
  ASSERT_EQ(latest.versions.size(), 2u);
  EXPECT_EQ(latest.versions[1].event, "$edit1");
  EXPECT_EQ(latest.latest_edit_event, "$edit2");
}

TEST(Model, PresenceRevisionTracksStatusChangesWithoutDuplicateRefreshes) {
  model kept;
  const account_id other{protocol::xmpp{}, "other@example.net"};
  kept.apply(change::presence_changed{other, with_juliet.id, {availability::away{}, "Working"}});
  kept.apply(change::presence_changed{romeo, with_juliet.id, {availability::online{}, {}}});
  ASSERT_NE(kept.accounts().find(romeo), nullptr);
  EXPECT_EQ(kept.accounts().find(romeo)->presence_revision, 1u);
  kept.apply(change::presence_changed{romeo, with_juliet.id, {availability::online{}, {}}});
  EXPECT_EQ(kept.accounts().find(romeo)->presence_revision, 1u);
  kept.apply(change::presence_changed{romeo, with_juliet.id, {availability::online{}, "Available"}});
  EXPECT_EQ(kept.accounts().find(romeo)->presence_revision, 2u);
  EXPECT_EQ(kept.accounts().find(other)->presence_revision, 1u);
  kept.apply(change::presence_changed{romeo, with_juliet.id, {availability::offline{}, {}}});
  EXPECT_EQ(kept.accounts().find(romeo)->presence_revision, 3u);
  EXPECT_EQ(kept.accounts().find(romeo)->presences.at(with_juliet.id).state, availability_t{availability::offline{}});
}
