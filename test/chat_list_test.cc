// SPDX-License-Identifier: AGPL-3.0-only
// Chat-list presentation stays stable when its scene tree is rebuilt.
import std;
import mux.core;
import mux.ui;
import splice;
import skiff.scene;
import skiff.paint;
import skia;
import gtest;

#include "gtest/gtest-macros.h"

namespace {
mux::conversation chat(std::string id) {
  mux::conversation out;
  out.id.id = std::move(id);
  out.kind = mux::conversation_kind::group{};
  out.members.push_back({.id = "@alice:example.org", .name = "Alice"});
  mux::message last;
  last.sender = "@alice:example.org";
  last.body.plain = "hello\nworld";
  out.timeline.push_back(std::move(last));
  return out;
}
}

TEST(ChatList, DraftAndInviteOverridePreviewWithoutLosingTimeOrTopic) {
  auto room = chat("precedence");
  room.row_topic = "General";
  mux::ui::conversation_view view;
  view.invite = mux::invite_info{.from = "@bob:example.org", .from_name = "Bob"};
  view.draft = "draft\ntext";
  auto preview = mux::ui::preview_of(room, view, {});
  EXPECT_EQ(preview.sender, "Draft:");
  EXPECT_EQ(preview.text, "draft text");
  EXPECT_TRUE(preview.draft);
  EXPECT_FALSE(preview.time.empty());
  ASSERT_TRUE(preview.topic);
  EXPECT_EQ(*preview.topic, "General");
  view.chosen = true;
  preview = mux::ui::preview_of(room, view, {});
  EXPECT_EQ(preview.sender, "Invite:");
  EXPECT_EQ(preview.text, "from Bob");
  EXPECT_FALSE(preview.draft);
  view.invite.reset();
  preview = mux::ui::preview_of(room, view, {});
  EXPECT_EQ(preview.sender, "Alice:");
  EXPECT_EQ(preview.text, "hello world");
  room.timeline.back().outgoing = true;
  EXPECT_EQ(mux::ui::preview_of(room, view, {}).sender, "You:");
}

TEST(ChatList, DirectMessagesHaveNoSenderPrefixAndEmptyForumsHaveNoTopicLine) {
  auto room = chat("direct");
  room.kind = mux::conversation_kind::direct{};
  EXPECT_TRUE(mux::ui::preview_of(room, {}, {}).sender.empty());
  room.row_topic = "General";
  room.timeline.clear();
  const auto preview = mux::ui::preview_of(room, {}, {});
  EXPECT_FALSE(preview.topic);
  EXPECT_TRUE(preview.time.empty());
  EXPECT_TRUE(preview.text.empty());
  EXPECT_EQ(mux::ui::conversation_height(room), mux::ui::kConversationRowHeight);
}

TEST(ChatList, MediaCaptionsAndKindsKeepTheirChatListLabels) {
  mux::message last;
  last.attachment = mux::attachment{.kind = mux::attachment_kind::image{}, .name = "photo.png"};
  last.body.plain = "photo.png";
  EXPECT_EQ(mux::ui::media_line(last), "\U0001F5BC Photo");
  last.body.plain = "A caption";
  EXPECT_EQ(mux::ui::media_line(last), "\U0001F5BC A caption");
  last.attachment->kind = mux::attachment_kind::image{.moves = true};
  last.body.plain = last.attachment->name;
  EXPECT_EQ(mux::ui::media_line(last), "\U0001F39E GIF");
  last.attachment->video = "video";
  EXPECT_EQ(mux::ui::media_line(last), "\U0001F3A5 Video");
  last.attachment = mux::attachment{.name = "voice.ogg", .mimetype = "audio/ogg"};
  last.body.plain = "voice.ogg";
  EXPECT_EQ(mux::ui::media_line(last), "\U0001F3A4 Voice message");
  last.attachment = mux::attachment{.name = "song.mp3", .mimetype = "audio/mpeg"};
  EXPECT_EQ(mux::ui::media_line(last), "\U0001F3B5 song.mp3");
  last.attachment = mux::attachment{};
  EXPECT_EQ(mux::ui::media_line(last), "\U0001F4CE File");
  last.attachment.reset();
  EXPECT_FALSE(mux::ui::media_line(last));
}

TEST(ChatList, HtmlPreviewKeepsMentionPillsAndDiscardsOtherLinks) {
  auto room = chat("mentions");
  room.timeline.back().body.html =
      R"(<a href="https://matrix.to/#/@alice:example.org">Alice</a> <a href="https://example.org">site</a>)";
  auto preview = mux::ui::preview_of(room, {}, {});
  EXPECT_NE(preview.text.find("Alice"), std::string::npos);
  EXPECT_NE(preview.text.find("site"), std::string::npos);
  ASSERT_EQ(preview.mentions.size(), 1u);
  EXPECT_TRUE(preview.mentions.front().pill);
  EXPECT_EQ(preview.mentions.front().target, "https://matrix.to/#/@alice:example.org");
  mux::ui::conversation_view draft;
  draft.draft = "replaced";
  EXPECT_TRUE(mux::ui::preview_of(room, draft, {}).mentions.empty());
}

// The row as the scene has it: its own parts are erased outside a release
// build, and not reached -- what it says it is, and what a press on it does.
TEST(ChatList, RowKeepsListSemanticsArrowCursorAndChoiceRequest) {
  skia::SkFont font;
  skiff::paint::defaultFont() = &font;
  mux::ui::ui_shared shared{};
  mux::ui::palette colours{};
  const mux::ui::ui_needs needs{.colours = &colours, .shared = &shared};
  auto room = chat("semantics");
  mux::ui::conversation_view view;
  view.name = "Room";
  view.chosen = true;
  skiff::scene::Scene tree(mux::ui::conversation_row(needs, room, view, {}));
  tree.layoutIfNeeded(skia::SkRect::MakeWH(300.0f, 200.0f));
  const auto said = tree.semanticsTree();
  // One node in a release build; else the list's item, and in it what is
  // pressed, named.
  const auto item = std::ranges::find_if(said, [](const skiff::scene::Semantics& one) {
    return spl::visit(spl::overloaded{[](skiff::scene::semantic_role::list_item) { return true; }, [](const auto&) { return false; }}, one.fRole);
  });
  ASSERT_NE(item, said.end());
  EXPECT_TRUE(item->fSelected);
  const auto row = std::ranges::find_if(said, [](const skiff::scene::Semantics& one) { return one.fLabel == "Room"; });
  ASSERT_NE(row, said.end());
  EXPECT_EQ(row->fActions.size(), 2u);
  // Over it, the arrow; pressed, one press for the program to deliver (the
  // chat chosen).
  const float x = row->fBounds.centerX(), y = row->fBounds.centerY();
  tree.dispatchPointer(skiff::scene::pointer::move{x, y});
  EXPECT_TRUE(spl::visit([](auto cursor) {
    return std::same_as<decltype(cursor), skiff::scene::cursor::arrow>;
  }, tree.cursor()));
  auto& work = skiff::scene::hostWork();
  work.pressed.clear();
  tree.dispatchPointer(skiff::scene::pointer::down{x, y, 1});
  tree.dispatchPointer(skiff::scene::pointer::up{x, y, 1});
  EXPECT_EQ(work.pressed.size(), 1u);
  work.pressed.clear();
  work.answers.clear();
  skiff::paint::defaultFont() = nullptr;
}

TEST(ChatList, FilteredForumRowsKeepTheHeightUsedByVirtualization) {
  mux::ui::ui_shared shared{};
  mux::ui::palette colours{};
  const mux::ui::ui_needs needs{.colours = &colours, .shared = &shared};
  auto room = chat("filtered-forum");
  room.row_topic = "General";
  room.timeline.back().service = true;
  mux::room_event_filter events;
  events.shown.fill(false);
  EXPECT_EQ(mux::newest(room, events), nullptr);
  EXPECT_FALSE(mux::ui::preview_of(room, {}, events).topic);
  skia::SkFont font;
  skiff::paint::defaultFont() = &font;
  skiff::scene::Scene tree(mux::ui::conversation_row(needs, room, {}, events));
  tree.layoutIfNeeded(skia::SkRect::MakeXYWH(0.0f, 0.0f, 300.0f, 200.0f));
  EXPECT_FLOAT_EQ(tree.root().bounds().height(), mux::ui::conversation_height(room));
  EXPECT_FLOAT_EQ(tree.root().bounds().height(), 82.0f);
  skiff::paint::defaultFont() = nullptr;
}
