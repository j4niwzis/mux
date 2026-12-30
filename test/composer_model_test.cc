// SPDX-License-Identifier: AGPL-3.0-only
// The composed field follows its models without being told which bars to
// show: what was not sent, what is answered, what is written -- each read
// from what is shown, the chat's or a thread's. As the scene says them: the
// field's own parts are erased outside a release build, and not reached.
import std;
import skia;
import skiff.paint;
import skiff.scene;
import skiff.bind;
import mux.core;
import mux.ui.base;
import mux.ui.messages;
import mux.plugin.threads.ui_top;
import mux.proto.xmpp.state;
import skiff.model;
import gtest;

#include "gtest/gtest-macros.h"

namespace {
namespace scene = skiff::scene;
struct composer_state {
  skia::SkFont font;
  mux::ui::palette colours;
  mux::ui::ui_shared shared;
  mux::ui::ui_needs needs{.colours = &colours, .shared = &shared};
  struct shown_root {
    skiff::model::Tracked<mux::ui::chat_shown> chat;
    skiff::model::Tracked<mux::ui::chat_compose> composing;
    skiff::model::Tracked<mux::ui::chat_draft> writing;
    skiff::model::Tracked<mux::ui::aside_compose> aside_composing;
    skiff::model::Tracked<mux::ui::aside_draft> aside_writing;
  };
  skiff::model::Model<shown_root, skiff::bind::NoReactions> shown{shown_root{}};
  void show(auto part) {
    using Part = decltype(part);
    shown.apply(skiff::model::over<Part>(skiff::model::setTo(std::move(part))));
  }
  mux::model chats;
  composer_state() { skiff::paint::defaultFont() = &font; }
  ~composer_state() { skiff::paint::defaultFont() = nullptr; }
  void choose(const mux::conversation_id& chat) {
    show(mux::ui::chat_shown{.chosen = chat});
  }
  // A frame: what is shown and the chats refreshed into the field, laid out.
  void frame(auto& tree) {
    skiff::bind::refresh(tree.root(), shown);
    skiff::bind::refresh(tree.root(), chats.chats());
    tree.layoutIfNeeded(skia::SkRect::MakeWH(600.0f, 400.0f));
  }
};
// Whether the field says this, in view: a button's name -- a line of text is
// not among what the scene says. The bar over the field with what is answered
// is known by its ✕, "Cancel".
bool says(auto& tree, std::string_view label) {
  return std::ranges::any_of(tree.semanticsTree(), [&](const scene::Semantics& one) {
    return one.fLabel == label && !one.fBounds.isEmpty();
  });
}
// Whether its text box has this written in it, in view.
bool writes(auto& tree, std::string_view value) {
  return std::ranges::any_of(tree.semanticsTree(), [&](const scene::Semantics& one) {
    return scene::isTextBox(one.fRole) && one.fValue == value && !one.fBounds.isEmpty();
  });
}

TEST(ComposerModel, FailedMessagesFollowTheChosenChatAndTheirRemoval) {
  composer_state state;
  const mux::account_id first{mux::protocol::xmpp{}, "alice@example.org"};
  const mux::account_id second{mux::protocol::xmpp{}, "bob@example.org"};
  const mux::conversation_id one{first, "room@example.org"};
  const mux::conversation_id other{second, "room@example.org"};
  state.chats.apply(mux::change::conversation_updated{.id = one});
  state.chats.apply(mux::change::conversation_updated{.id = other});
  state.chats.apply(mux::change::message_added{mux::message{
      .in = one, .id = "unsent", .outgoing = true, .delivery = mux::delivery::failed{}}});
  state.choose(one);
  scene::Scene tree(mux::ui::composer_bar<>(state.needs));
  state.frame(tree);
  EXPECT_TRUE(says(tree, "Resend all"));
  // The same room name in another account must not see the first's failure.
  state.choose(other);
  state.frame(tree);
  EXPECT_FALSE(says(tree, "Resend all"));
  state.choose(one);
  state.frame(tree);
  EXPECT_TRUE(says(tree, "Resend all"));
  state.chats.apply(mux::change::message_discarded{one, "unsent"});
  state.frame(tree);
  EXPECT_FALSE(says(tree, "Resend all"));
}

TEST(ComposerModel, ReplyContextReadsTheShownModelAndKeepsTheDraft) {
  composer_state state;
  const mux::account_id account{mux::protocol::xmpp{}, "alice@example.org"};
  const mux::conversation_id chat{account, "bob@example.org"};
  state.chats.apply(mux::change::conversation_updated{.id = chat});
  // Connected: one may write, and the field is there.
  state.shared.protocol_states.insert_or_assign(account, mux::proto::xmpp::state{.online = true});
  state.choose(chat);
  state.show(mux::ui::chat_draft{.now = {.text = "draft"}});
  scene::Scene tree(mux::ui::composer_bar<>(state.needs));
  state.frame(tree);
  EXPECT_FALSE(says(tree, "Cancel"));
  EXPECT_TRUE(writes(tree, "draft"));
  state.show(mux::ui::chat_compose{mux::ui::compose::reply{"event"},
      mux::ui::compose_context{mux::ui::icon::reply{}, "Reply to Bob", "Earlier message"}});
  state.frame(tree);
  EXPECT_TRUE(says(tree, "Cancel"));
  EXPECT_TRUE(writes(tree, "draft"));
  state.show(mux::ui::chat_compose{});
  state.frame(tree);
  EXPECT_FALSE(says(tree, "Cancel"));
  EXPECT_TRUE(writes(tree, "draft"));
}

// A thread's field reads its own parts of what is shown -- what it answers,
// what is written in it -- and the chat's field none of them.
TEST(ComposerModel, AThreadsFieldReadsItsOwnPartsOfWhatIsShown) {
  composer_state state;
  scene::Scene thread_field(mux::ui::composer_bar<mux::plugins::threads::in_thread>(state.needs));
  scene::Scene chat_field(mux::ui::composer_bar<>(state.needs));
  state.show(mux::ui::aside_draft{.now = {.text = "thread draft"}});
  state.show(mux::ui::aside_compose{mux::ui::compose_context{mux::ui::icon::reply{}, "Thread reply", "Message"}});
  state.frame(thread_field);
  state.frame(chat_field);
  EXPECT_TRUE(says(thread_field, "Cancel"));
  EXPECT_TRUE(writes(thread_field, "thread draft"));
  EXPECT_FALSE(says(chat_field, "Cancel"));
  EXPECT_FALSE(writes(chat_field, "thread draft"));
  state.show(mux::ui::aside_compose{});
  state.frame(thread_field);
  EXPECT_FALSE(says(thread_field, "Cancel"));
  EXPECT_TRUE(writes(thread_field, "thread draft"));
}
}  // namespace
