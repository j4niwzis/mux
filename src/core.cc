// SPDX-License-Identifier: AGPL-3.0-only
// mux.core: one model for every protocol mux speaks -- accounts,
// conversations, messages, presence -- and the changes to it, as values.
//
// The protocols fill it from the network's thread, as changes; the UI reads
// it on its own thread, applying the changes a frame at a time. A change is
// a plain value in a std::variant: what happened, not a call to make, so it
// can cross the threads in a queue and be applied, logged or tested alike.
export module mux.core;

import std;
import splice;
// The protocols, as tags in their own namespaces, and protocol_t: one list;
// and each one's account state, protocol_state_t.
export import mux.proto.tags;
export import mux.proto.state;
// What the model is made of; the changes and the model are here -- each
// protocol's own changes too (mux.proto.changes).
export import mux.core.ids;
export import mux.proto.changes;
export import mux.plugins.changes;

export namespace mux {

// What the model asks of a plugin's part of a chat (mux.plugins.model),
// where the part says nothing: no message its own to keep aside, none it
// is about, nothing told, no list kept. A plugin's part says otherwise by
// its own overloads, found by its type -- more special than these.
namespace aside_defaults {
template <class Part, class Message>
std::vector<Message>* aside_list(Part&, const Message&) {
  return nullptr;
}
template <class Part, class Message>
const std::string* aside_about(const Part&, const Message&) {
  return nullptr;
}
template <class Part, class Message>
void noted(const Part&, Message&, const Message&, bool) {}
template <class Part, class F>
void each_aside(Part&, F&&) {}
template <class Part>
const std::vector<message>* aside_by(const Part&, const std::string&) {
  return nullptr;
}
// Generic in the message too, as aside_about is: a plugin's own
// (chat_part<Message>, Message) is then more specialized than this, not
// ambiguous with it.
template <class Part, class Message>
bool kept_about(const Part&, const Message&) {
  return false;
}
// A message's own part: what it is kept aside about, said and restored
// (the store keeps it across a restart).
template <class Part>
const std::string* about_said(const Part&) {
  return nullptr;
}
template <class Part>
void about_restored(Part&, const std::string&) {}
// A message to be sent aside about one: what a chat's part puts in its
// parts.
template <class Part, class Parts>
void aside_placed(const Part&, Parts&, const std::string&) {}
}  // namespace aside_defaults
// What the model hears of a chat, to the plugins' parts of it that hear it
// (their own overloads, found by their type, more special than these): a
// message come live, at its end; who is in it now, and who was.
namespace heard_defaults {
template <class Part, class Message>
void message_came(Part&, const Message&) {}
template <class Part, class Members>
void members_now(Part&, const Members&, const Members&) {}
}  // namespace heard_defaults
template <class Where, class Message>
void parts_heard_message(Where& where, const Message& one) {
  std::apply([&](auto&... part) {
    using heard_defaults::message_came;
    (message_came(part, one), ...);
  }, where.plugins);
}
template <class Where, class Members>
void parts_heard_members(Where& where, const Members& before, const Members& after) {
  std::apply([&](auto&... part) {
    using heard_defaults::members_now;
    (members_now(part, before, after), ...);
  }, where.plugins);
}
// The messages a plugin's part of a chat holds on to, by their ids -- the
// pinned, for one: kept among the quoted, fetched where they are not loaded
// (held_ids; its own overload, more special than this).
namespace held_defaults {
template <class Part>
const std::vector<std::string>& held_ids(const Part&) {
  static const std::vector<std::string> none;
  return none;
}
}  // namespace held_defaults
template <class Where, class F>
void each_held_id(const Where& where, F&& f) {
  std::apply([&](const auto&... part) {
    using held_defaults::held_ids;
    ((std::ranges::for_each(held_ids(part), f)), ...);
  }, where.plugins);
}
template <class Where>
[[nodiscard]] bool parts_hold(const Where& where, const std::string& id) {
  return std::apply([&](const auto&... part) {
    using held_defaults::held_ids;
    return (std::ranges::contains(held_ids(part), id) || ...);
  }, where.plugins);
}
// Where a chat holds a message, and which of those places a lookup goes
// through (conversation's model, held_message_in): said by each that looks.
struct held_in {
  bool timeline = true;  // the chat's timeline, newest first
  bool aside = true;     // what a plugin keeps aside (a thread's answers)
  bool quoted = false;   // fetched for a quote, not in the timeline
  bool latest = false;   // the newest, kept while the chat is a window elsewhere
};
// Every list of messages the plugins keep aside in a chat -- out of its
// timeline (a thread's answers, for one) -- given to f.
template <class Where, class F>
void each_aside_of(Where& where, F&& f) {
  std::apply([&](auto&... part) {
    using aside_defaults::each_aside;
    (each_aside(part, f), ...);
  }, where.plugins);
}
// The list a plugin keeps aside about a message (a thread's answers, about
// its root), where one keeps one.
template <class Where>
[[nodiscard]] const std::vector<message>* aside_for(const Where& where, const std::string& about) {
  const std::vector<message>* out = nullptr;
  std::apply([&](const auto&... part) {
    using aside_defaults::aside_by;
    ((out = out ? out : aside_by(part, about)), ...);
  }, where.plugins);
  return out;
}
// Whether a plugin keeps a list aside about a message, held here or not yet
// (a thread's root, its answers counted by the server).
template <class Where>
[[nodiscard]] bool has_aside(const Where& where, const message& one) {
  return std::apply([&](const auto&... part) {
    using aside_defaults::kept_about;
    return (kept_about(part, one) || ...);
  }, where.plugins);
}
// What a message says it is kept aside about, from its own parts alone:
// what the store keeps; and that put back in them.
[[nodiscard]] inline std::optional<std::string> said_about(const message& one) {
  return std::apply([](const auto&... mine) {
    using aside_defaults::about_said;
    std::optional<std::string> out;
    ((out = out ? out : (about_said(mine) ? std::optional<std::string>(*about_said(mine)) : std::nullopt)), ...);
    return out;
  }, one.plugins);
}
// The plugins' parts of a message sent aside about one (an answer into a
// thread), as the chat's parts place it.
[[nodiscard]] inline plugin_message_parts placed_aside(const conversation& where, const std::string& about) {
  plugin_message_parts out{};
  std::apply([&](const auto&... part) {
    using aside_defaults::aside_placed;
    (aside_placed(part, out, about), ...);
  }, where.plugins);
  return out;
}
inline void restore_about(message& one, const std::string& about) {
  std::apply([&](auto&... mine) {
    using aside_defaults::about_restored;
    (about_restored(mine, about), ...);
  }, one.plugins);
}
// What a message a plugin keeps aside is about (a thread's answer: its
// root), where one keeps it.
template <class Where>
[[nodiscard]] std::optional<std::string> about_of(const Where& where, const message& one) {
  std::optional<std::string> out;
  std::apply([&](const auto&... part) {
    using aside_defaults::aside_about;
    const auto ask = [&](const auto& mine) {
      if (const std::string* about = aside_about(mine, one); !out && about)
        out = *about;
    };
    (ask(part), ...);
  }, where.plugins);
  return out;
}
// The message an edit event wrote -- its latest text, or one of its earlier
// versions -- in the timeline or kept aside: what a reaction some clients put
// on the edit (not on what it edited) is on. None for an empty id.
[[nodiscard]] inline const message* edited_by(const conversation& where, std::string_view event) {
  if (event.empty())
    return nullptr;
  const auto wrote = [&](const message& one) {
    return one.latest_edit_event == event || std::ranges::contains(one.versions, event, &message::version::event);
  };
  if (const auto found = std::ranges::find_if(where.timeline, wrote); found != where.timeline.end())
    return &*found;
  const message* out = nullptr;
  each_aside_of(where, [&](const std::vector<message>& list) {
    if (const auto found = std::ranges::find_if(list, wrote); !out && found != list.end())
      out = &*found;
  });
  return out;
}

namespace change {

struct notifications_changed {
  account_id by;
  std::optional<std::string> room;
  notification_choices choices;
  bool sound_shared = true;
};

struct connection_changed {
  account_id account;
  connection_t state;
};


// Something done that is said to the user, as a notice: its heading, and
// what it says.
struct notice {
  account_id by;
  std::string heading;
  std::string what;
};

// Something asked of the server that it refused: said to the user, as a
// notice, with what the server gave as its reason.
// A person's sessions, as their keys list them: each by its id and name,
// and whether it is verified -- cross-signed by them, or by emoji here.
struct device_view {
  std::string id;
  std::string name;
  bool verified = false;
  friend bool operator==(const device_view&, const device_view&) = default;
};
struct devices_listed {
  account_id by;
  std::string user;
  std::vector<device_view> devices;
};
struct trust_changed {
  account_id by;
  std::string user;
  trust_t now;
};
struct refused {
  account_id by;
  std::string what;
};

// An account the program no longer has: everything of it goes.
struct account_removed {
  account_id account;
};

struct conversation_updated {
  // The whole of what is known of it, except its timeline.
  conversation_id id;
  conversation_kind_t kind = conversation_kind::direct{};
  std::string name;
  std::optional<std::string> avatar;
  std::optional<std::string> topic;
  bool encrypted = false;
  std::int64_t unread = 0;
  // When it was turned on (m.room.encryption's time): what was said before
  // was said in the clear, and is not marked for it.
  std::optional<std::chrono::sys_time<std::chrono::milliseconds>> encrypted_since;
  std::int64_t highlights = 0;
  bool space = false;
  std::vector<std::string> children;
  std::vector<std::string> groups;
  std::int64_t member_count = 0;
  std::optional<std::string> alias;
  emote_list emotes;
  emote_list stickers;
  room_part_t theirs;  // its protocol's own part of it
  // Upgraded away: the room it continues in (m.room.tombstone), and what
  // its tombstone said; and the room this one continues, where it does.
  std::vector<std::string> other_aliases;
  // Invited to, not joined: who asked.
  std::optional<invite_info> invite;
};

// The user's own read position, as the server says it: their receipt from
// another device, or this one's echoed.
struct read_marker {
  conversation_id in;
  std::string event;
};


// A picture or a file as its protocol fetched it: the bytes, what they
// What an account's protocol says it is now -- its stream up, what its server
// has -- for its extension points to decide by.
struct protocol_state_changed {
  account_id account;
  protocol_state_t now;
};

// were fetched for, and the source they were fetched by.
struct avatar_loaded {
  media_use_t use;
  std::string source;  // the mxc:// or hash it was fetched by
  std::string bytes;
};

// How far a picture or a file being fetched whole has come, 0 to 1, by the
// source it is fetched by: for its loader to show.
struct preview_loaded {
  std::string url;
  link_preview preview;
};

// A room looked up before joining it: by whom, as the link named it, and
// what came of it.
struct room_previewed {
  account_id by;
  std::string asked;
  room_preview preview;
};


// A room the user made, to be shown once it is: a direct chat or a group.
struct room_created {
  conversation_id id;
};

struct media_progress {
  std::string source;
  float done = 0.0f;
};

// A session an account was given -- a Matrix access token and device -- to
// be kept, so the next start goes on with it rather than logging in again.

// Who is in a group now: the whole list.
struct members_changed {
  conversation_id in;
  std::vector<member> members;
  std::vector<knock_request> knocking;  // asking to join
};

struct conversation_removed {
  conversation_id id;
};

struct presence_changed {
  account_id account;
  std::string contact;
  mux::presence now;
};

// A message that arrived, or was sent from here; one with an id already
// kept replaces it (the echo of one sent, a corrected one).
struct message_added {
  mux::message message;
  placement_t where = placement::at_end{};
};

// A window of a chat's history opened in place of its timeline: emptied,
// to be filled by the messages in_window that follow, and paged back from
// `history_from` and forward from `future_from` -- none where it reaches
// the newest, and is live.
struct window_opened {
  conversation_id in;
  std::optional<std::string> history_from;
  std::optional<std::string> future_from;
  // The message it was asked around, where a jump asked for it.
  std::optional<std::string> around = std::nullopt;
};
// A window paged forward: where to go on from, or none where the newest
// was met and it is live again.
struct window_extended {
  conversation_id in;
  std::optional<std::string> future_from;
};

struct message_edited {
  conversation_id in;
  std::string id;
  mux::body now;
  // Who edited it: applied only where they sent what it edits. Anyone in a
  // room could otherwise rewrite anyone's message.
  std::optional<std::string> by;
  // Came from the server in the clear: never applied to a message that came
  // encrypted -- the server could otherwise rewrite it (review 4, H3).
  bool plain = false;
  // When it was edited, where the protocol says: what replaced the text
  // before it, in the message's edit history. Now, where it does not.
  std::chrono::sys_time<std::chrono::milliseconds> at{};
  std::string event;  // the replacement event, not the original message
};

// A message that came encrypted and was read so.
struct message_encrypted {
  conversation_id in;
  std::string id;
  // From a device its sender cross-signed.
  bool verified = false;
  // Read with a key that came from the backup or an import, not from its
  // sender: its authenticity cannot be guaranteed on this device (Element's
  // words).
  bool imported = false;
};

struct message_redacted {
  conversation_id in;
  std::string id;
  // Who deleted it, where it is known: the user -- what they deleted is gone
  // -- or anyone else, and it is kept whole where deleted messages are shown.
  std::optional<std::string> by;
  // Why, where the redaction says.
  std::optional<std::string> reason;
};

// A message sent from here, known by a local id until the server answered
// with its own: from now on it is known by that one -- and where the echo
// came first and is already kept under it, the local one goes.
struct message_acknowledged {
  conversation_id in;
  std::string local_id;
  std::string id;
};

struct delivery_changed {
  conversation_id in;
  std::string id;
  delivery_t now;
};

// A message sent from here that the server never took, let go: taken out
// of the chat, as Element's "Delete" does with one not sent.
struct message_discarded {
  conversation_id in;
  std::string id;
};

struct reaction_changed {
  conversation_id in;
  std::string id;
  std::string key;
  std::string who;
  bool added = true;
  // The reaction's own event, and when it was sent, where it is one.
  std::string event{};
  std::chrono::sys_time<std::chrono::milliseconds> at{};
  // Come as it happened -- not read back from the history.
  bool live = false;
  std::optional<std::string> shortcode;
};

// A message that mentions the user, come as it happened.
struct mentioned {
  conversation_id in;
  std::string event;
  std::chrono::sys_time<std::chrono::milliseconds> at{};
};
// The messages of a chat on screen now: what is for the user in them is
// seen -- as tdesktop marks a mention read, once it is shown, not when the
// chat is scrolled past it.
struct marks_shown {
  conversation_id in;
  std::vector<std::string> shown;
};
// A reaction to one of the user's messages, found catching up: marked even
// where that message is not loaded.
struct reacted_to_mine {
  conversation_id in;
  std::string event;
  std::string target;
  std::chrono::sys_time<std::chrono::milliseconds> at{};
};
// The user directory searched: who it found for what was asked.
struct people_found {
  account_id by;
  std::string query;
  std::vector<found_person> people;
};
// A person's profile, as their server gives it: their name and their
// picture -- one met outside the room, a forward's sender.
struct profile_found {
  account_id by;
  std::string user;
  std::optional<std::string> name;
  std::optional<std::string> avatar;
  std::optional<profile_details> details;
};
// Completion of an explicit profile edit. UI drafts survive a refusal.
struct profile_saved { account_id by; std::optional<std::string> error; };
// A server's public directory, searched: what it listed.
struct directory_listed {
  account_id by;
  std::string server;
  std::string query;
  std::vector<directory_room> rooms;
  // A space's rooms and spaces, joined or not, where it is its listing.
  std::optional<std::string> space;
  // Where the next page starts, where there is one; and whether this is a
  // further page, to go after what was listed.
  std::optional<std::string> next;
  bool more = false;
};
// A mark of a kind, gone to: the one named, else the oldest.
// Marks seen before, read back from the disk: not to be unread again.
struct marks_seen {
  conversation_id in;
  std::vector<std::string> events;
};
struct mark_taken {
  conversation_id in;
  mark_kind_t kind;
  std::optional<std::string> event;
};

// History paged back to its beginning, or further to go from.
struct history_position {
  conversation_id in;
  std::optional<std::string> from;
  // As a page's messages say it (placement::at_start::generation).
  std::uint64_t generation = 0;
};
// A sync's messages come cut short: older ones were sent that it does not
// give, and this is where to page back from for them -- a gap before the
// first of what it gives, not where the chat's oldest held message pages
// back from (history_position). Said as one, a sync's token was taken for
// the chat's own: every later page back from its top asked for what lay
// just before the newest batch -- the middle of what was held -- and the
// chat paged through it a page an ask before anything older came (a
// tester's: scrolled to the top, nothing loaded until a reply jumped to
// opened a window of its own).
struct sync_gap {
  conversation_id in;
  std::string from;
};
// The first message of a chat from a time on, as its account found it
// (find_message_at): none where there is none from then.
struct message_found_at {
  conversation_id in;
  std::optional<std::string> id;
};
// An event the server says is not there -- not found, or not this user's
// to see: the marks on it let go, for nothing will ever show it.
struct event_missing {
  conversation_id in;
  std::string id;
  // Shown under another's id instead: an edit, in the message it edits.
  std::optional<std::string> instead{};
};

}  // namespace change

// The changes every protocol says, here; and each protocol's own, from its
// change list -- changes_type(state), found by ADL in its folder (mux.proto.
// <p>.changes), none where it gives none; and the plugins', in one list
// (mux.plugins.changes) -- all one variant.
using core_changes = spl::variant<change::notifications_changed, change::protocol_state_changed, change::trust_changed, change::devices_listed, change::message_encrypted, change::connection_changed, change::refused, change::notice, change::account_removed, change::conversation_updated, change::conversation_removed, change::presence_changed, change::message_added, change::message_edited, change::message_redacted, change::message_acknowledged, change::delivery_changed, change::message_discarded, change::reaction_changed, change::history_position, change::sync_gap, change::message_found_at, change::event_missing, change::members_changed, change::avatar_loaded, change::read_marker, change::window_opened, change::window_extended, change::media_progress, change::room_created, change::preview_loaded, change::room_previewed, change::mentioned, change::marks_shown, change::mark_taken, change::marks_seen, change::reacted_to_mine, change::directory_listed, change::people_found, change::profile_found, change::profile_saved>;
namespace changes_defaults {
constexpr type_tag<change_list<>> changes_type(const auto&) { return {}; }
}  // namespace changes_defaults
template <class Tag>
constexpr auto changes_type_of() {
  using changes_defaults::changes_type;
  return changes_type(state_of<Tag>{});
}
template <class Tag>
using changes_of = typename decltype(changes_type_of<Tag>())::type;
template <class Variant, class... Lists>
struct with_changes {
  using type = Variant;
};
template <class... Have, class... Theirs, class... Lists>
struct with_changes<spl::variant<Have...>, change_list<Theirs...>, Lists...>
    : with_changes<spl::variant<Have..., Theirs...>, Lists...> {};
template <class>
struct all_changes;
template <class... Tags>
struct all_changes<protocol_list<Tags...>> {
  using type = typename with_changes<core_changes, changes_of<Tags>..., plugin_changes>::type;
};
using change_t = all_changes<protocols>::type;

// Whether a change is a protocol's own: one of its list's.
template <class Change, class... Cs>
constexpr bool lists_change(change_list<Cs...>) {
  struct all : type_tag<Cs>... {};
  return std::derived_from<all, type_tag<Change>>;
}
template <class Change, class... Tags>
constexpr bool protocols_change(protocol_list<Tags...>) {
  return (lists_change<Change>(changes_of<Tags>{}) || ...);
}
template <class Change>
concept protocol_change = protocols_change<Change>(protocols{});
// Whether a change is a plugin's own: one of the plugins' list's
// (mux.plugins.changes) -- its part of the program takes it, not the model.
template <class Change>
concept plugin_change = lists_change<Change>(plugin_changes{});
// A plugin's change of a chat's part of its own (applied_to); and one that
// touches nothing a message's row shows (Change::chat_only).
template <class Change>
concept chat_applied = plugin_change<Change> && requires(const Change& one, conversation& where) {
  one.in;
  applied_to(one, where);
};
template <class Change>
concept quiet_chat_applied = chat_applied<Change> && requires { Change::chat_only; };

// The model: every account, and every change applied to it.
// What a protocol's own change does to the model: nothing, unless the
// protocol says (changed_in, by ADL on its change).
namespace model_defaults {
inline void changed_in(auto&, const auto&) {}
}  // namespace model_defaults

// The chats, as the model keeps them: every account, by its id, and each
// account's conversations, by theirs -- lists of a skiff model, changed by
// its edits, so that what shows one chat is told of that chat's changes.
struct chats_root {
  skiff::model::Keyed<account_id, account> accounts;
};
struct chats_reactions {};
using chats_model = skiff::model::Model<chats_root, chats_reactions>;

class model {
 public:
  // A message deleted is shown where it was, marked -- or taken out.
  bool show_deleted = false;
  // A removal shown where the message was -- who removed it and why, none
  // of what it said -- where deleted messages are not shown whole.
  bool show_removals = false;
  // The links' previews, by their URLs: as fetched this session.
  std::map<std::string, link_preview> previews;
  // Rooms not joined here whose server said they are there, by the address
  // a message names them by, and each one's name as its server gave it: as
  // asked this session.
  std::map<std::string, std::string, std::less<>> rooms_found;

  const skiff::model::Keyed<account_id, account>& accounts() const noexcept { return chats_.root().accounts; }
  // The chats as the skiff model holds them: what binds to them.
  [[nodiscard]] const chats_model& chats() const noexcept { return chats_; }
  [[nodiscard]] chats_model& chats() noexcept { return chats_; }
  // What an account knows of a person's encryption identity, where it said.
  // How many times what is known of anyone's identity changed: what shows
  // it is made again when it moves.
  [[nodiscard]] std::uint64_t trust_revision() const { return trust_revision_; }
  // This session of an account: its ID and key, where encryption runs.
  // A person's sessions, where their account listed them.
  [[nodiscard]] const std::vector<change::device_view>* devices_of(const account_id& by, const std::string& user) const {
    const auto found = devices_.find({by, user});
    return found == devices_.end() ? nullptr : &found->second;
  }
  [[nodiscard]] std::optional<trust_t> trust_of(const account_id& by, const std::string& user) const {
    const auto found = trust_.find({by, user});
    return found == trust_.end() ? std::nullopt : std::optional<trust_t>(found->second);
  }

  void add(account_id id, std::string display_name = {}) {
    this->in_account(id, [&](account& made) { made.display_name = std::move(display_name); });
  }

  // A chat, where the model has it: as const as the model it is asked of.
  [[nodiscard]] const conversation* chat_in(const conversation_id& id) const {
    const account* found = this->accounts().find(id.account);
    return found == nullptr ? nullptr : found->conversations.find(id.id);
  }
  const conversation* find(const conversation_id& id) const { return this->chat_in(id); }
  // For a protocol's own change (changed_in): a chat it changes, where the
  // model has it, and a message in it -- a room's part, a poll's counts in a
  // message's part. Only while the change is applied: the edit it is made in.
  [[nodiscard]] conversation* chat_to_change(const conversation_id& id) {
    if (editing_ == nullptr)
      return nullptr;
    account* found = editing_->accounts.find(id.account);
    return found == nullptr ? nullptr : found->conversations.find(id.id);
  }
  [[nodiscard]] message* message_to_change(const conversation_id& in, std::string_view id) {
    conversation* chat = this->chat_to_change(in);
    if (chat == nullptr)
      return nullptr;
    const auto found = std::ranges::find(chat->timeline, id, &message::id);
    return found == chat->timeline.end() ? nullptr : &*found;
  }

  void apply(const change_t& what) {
    spl::visit([this](const auto& one) { on(one); }, what);
  }

  // The user has read a chat up to a message: kept, sent or not.
  void read_up_to(const conversation_id& id, std::string message) {
    if (this->chat_in(id) != nullptr)
      this->in_chat(id, [&](conversation& where) {
        if (where.read_up_to) {
          const auto before = std::ranges::find(where.timeline, *where.read_up_to, &mux::message::id);
          const auto after = std::ranges::find(where.timeline, message, &mux::message::id);
          if (before != where.timeline.end() && after != where.timeline.end() && after < before)
            return;
        }
        where.read_up_to = std::move(message);
      });
  }
  // A jump let go before its window came (its loader's cross): that window,
  // and the messages that fill it, not taken when they come -- else the
  // chat went to it all the same, the jump stopped only on the screen (a
  // tester's). `around` none: a jump asked again, whatever it asks taken.
  void refuse_window(const conversation_id& id, std::optional<std::string> around) {
    if (around)
      windows_refused_.insert_or_assign(id, std::move(*around));
    else
      windows_refused_.erase(id);
  }
  // Which window of a chat's history its timeline holds (see stale_page):
  // a page is asked tagged with it, plus one.
  [[nodiscard]] std::uint64_t window_generation(const conversation_id& id) const {
    const auto found = generations_.find(id);
    return found == generations_.end() ? 0 : found->second;
  }
  // A chat read now: the last to lose its history.
  void touch(const conversation_id& id) {
    if (this->chat_in(id) != nullptr)
      this->in_chat(id, [&](conversation& where) { where.read_at = ++read_tick_; });
  }
  // The messages held, least recently used first out: past `budget` in
  // all, the chats read longest ago keep only their last message -- what
  // the list shows of them -- and page back from their newest when read
  // again, what comes twice being one by its id. `keep`, the chat being
  // read, keeps all of its.
  void trim(std::size_t budget, const std::optional<conversation_id>& keep) {
    std::size_t held = 0;
    std::vector<const conversation*> order;
    for (const auto& [id, one] : this->accounts())
      for (const auto& [key, chat] : one.conversations) {
        held += chat.timeline.size();
        if (chat.timeline.size() > 1 && (!keep || chat.id != *keep))
          order.push_back(&chat);
      }
    if (held <= budget)
      return;
    std::ranges::sort(order, {}, &conversation::read_at);
    std::vector<conversation_id> trimmed;
    for (const conversation* chat : order) {
      if (held <= budget)
        break;
      held -= chat->timeline.size() - 1;
      trimmed.push_back(chat->id);
    }
    // Each trimmed in its place: its newest kept -- the newest there is,
    // where it is a window away from it, which is let go with the rest: it
    // is live again.
    chats_.beginBatch();
    for (const conversation_id& id : trimmed)
      ++generations_[id];
    for (const conversation_id& id : trimmed)
      this->in_chat(id, [](conversation& chat) {
        const message last = newest(chat) ? *newest(chat) : chat.timeline.back();
        // Release the old backing allocation as well as its messages.
        chat.timeline = std::vector<message>{last};
        chat.detached = false;
        chat.future_from.reset();
        chat.history_from = std::string();  // from the newest
      });
    chats_.endBatch();
  }
  // Changes applied as one batch: what binds to the model told once, after.
  template <std::ranges::input_range Changes>
  void apply_all(const Changes& all) {
    chats_.beginBatch();
    for (const change_t& one : all)
      this->apply(one);
    chats_.endBatch();
  }

 private:
  // An account changed in its place, made where it is not there yet.
  template <class F>
  void in_account(const account_id& id, F&& change) {
    if (!this->accounts().contains(id))
      (void)chats_.apply(skiff::model::put<account>(id, account{.id = id}));
    (void)chats_.apply(skiff::model::edit(skiff::model::placeOf<account, chats_root>(id), [&](account& kept) { change(kept); }));
  }
  // A chat changed in its place, made where it is not there yet: only it is
  // told of the change, nothing else in the model.
  template <class F>
  void in_chat(const conversation_id& id, F&& change) {
    this->in_chat_quietly(id, [&](conversation& kept) {
      change(kept);
      ++kept.timeline_revision;
    });
  }
  // A change of the chat that none of its messages' rows shows (who is
  // typing): its timeline_revision left as it is.
  template <class F>
  void in_chat_quietly(const conversation_id& id, F&& change) {
    if (this->chat_in(id) == nullptr)
      this->in_account(id.account, [&](account& kept) {
        if (!kept.conversations.contains(id.id))
          kept.conversations.put(id.id, conversation{.id = id});
      });
    (void)chats_.apply(skiff::model::edit(skiff::model::placeOf<conversation, chats_root>(id.account, id.id),
                                          [&](conversation& kept) { change(kept); }));
  }
  // The copy of the newest kept while the chat is a window elsewhere, where it
  // is the message changed: changed as the timeline's is, the list saying
  // what the chat says.
  template <class Change>
  static void in_latest(conversation& where, std::string_view id, Change change) {
    if (where.latest && where.latest->id == id)
      change(*where.latest);
  }
  // A message found where the chat holds it, through the places held_in
  // says -- said by each that looks, one way of looking for all. Each
  // looked through its own: a reaction to a thread's answer was looked for in
  // the timeline and the quotes before it was taken, found in neither, and
  // kept waiting for good, its message there all along; a thread's answer
  // said delivered was passed over the same way.
  template <class Where>
  using held_t = std::conditional_t<std::is_const_v<Where>, const message*, message*>;
  template <class Where>
  static held_t<Where> held_message_in(Where& where, std::string_view id, held_in in) {
    if (in.timeline)
      for (auto it = where.timeline.rbegin(); it != where.timeline.rend(); ++it)
        if (it->id == id)
          return &*it;
    if (in.aside) {
      held_t<Where> out = nullptr;
      each_aside_of(where, [&](auto& list) {
        for (auto& one : list)
          if (!out && one.id == id)
            out = &one;
      });
      if (out)
        return out;
    }
    if (in.quoted)
      if (const auto found = where.quoted.find(std::string(id)); found != where.quoted.end())
        return &found->second;
    if (in.latest && where.latest && where.latest->id == id)
      return &*where.latest;
    return nullptr;
  }
  // A message of the chat's own: in the timeline, or kept aside by a plugin.
  static message* message_in(conversation& where, std::string_view id) { return held_message_in(where, id, held_in{}); }
  // A message one kept aside is about (a thread's root), where it is held:
  // in the timeline, or fetched aside.
  static message* about_of(conversation& where, const std::string& root) {
    return held_message_in(where, root, held_in{.aside = false, .quoted = true});
  }
  // The list a plugin keeps a message aside in, where one claims it (a
  // thread's answer: its thread's), with the plugin's part of the chat:
  // given to f. Whether one did.
  template <class F>
  static bool aside_of(conversation& where, const message& one, F&& f) {
    bool claimed = false;
    std::apply([&](auto&... part) {
      const auto claim = [&](auto& mine) {
        using aside_defaults::aside_list;
        if (claimed)
          return;
        if (std::vector<message>* list = aside_list(mine, one)) {
          claimed = true;
          f(mine, *list);
        }
      };
      (claim(part), ...);
    }, where.plugins);
    return claimed;
  }
  void on(const change::connection_changed& one) {
    this->in_account(one.account, [&](account& kept) { kept.state = one.state; });
  }
  void on(const change::account_removed& one) {
    (void)chats_.apply(skiff::model::take<account>(one.account));
  }
  // Whether two of a kind are the same: by their == where they have one, and
  // taken to differ where they have none.
  template <class T>
    requires std::equality_comparable<T>
  [[nodiscard]] static bool same_value(const T& a, const T& b) {
    return a == b;
  }
  template <class T>
  [[nodiscard]] static bool same_value(const T&, const T&) {
    return false;
  }
  // What a chat's update says, all as the chat has it already.
  [[nodiscard]] static bool same_as_held(const conversation& kept, const change::conversation_updated& one) {
    return same_value(kept.kind, one.kind) && kept.name == one.name && kept.avatar == one.avatar && kept.topic == one.topic &&
           kept.encrypted == one.encrypted && kept.encrypted_since == one.encrypted_since && kept.unread == one.unread &&
           kept.highlights == one.highlights && kept.space == one.space && kept.children == one.children && kept.groups == one.groups &&
           kept.member_count == one.member_count && kept.alias == one.alias && same_value(kept.emotes, one.emotes) &&
           same_value(kept.stickers, one.stickers) && same_value(kept.theirs, one.theirs) && kept.other_aliases == one.other_aliases &&
           same_value(kept.invite, one.invite);
  }
  void on(const change::conversation_updated& one) {
    // Nothing new: the chat not touched. Each sync sends the rooms that had
    // anything in them again, as they are, and every one of them moved its
    // revision -- the chat list and the window of messages made again for
    // what had not changed.
    if (const conversation* held = this->chat_in(one.id); held != nullptr && same_as_held(*held, one))
      return;
    this->in_chat(one.id, [&](conversation& kept) {
    kept.kind = one.kind;
    kept.name = one.name;
    kept.avatar = one.avatar;
    kept.topic = one.topic;
    kept.encrypted = one.encrypted;
    kept.encrypted_since = one.encrypted_since;
    kept.unread = one.unread;
    kept.highlights = one.highlights;
    kept.space = one.space;
    kept.children = one.children;
    kept.groups = one.groups;
    kept.member_count = one.member_count;
    kept.alias = one.alias;
    kept.emotes = one.emotes;
    kept.stickers = one.stickers;
    kept.theirs = one.theirs;
    kept.other_aliases = one.other_aliases;
    kept.invite = one.invite;
  });
  }
  void on(const change::conversation_removed& one) {
    if (this->accounts().contains(one.id.account))
      this->in_account(one.id.account, [&](account& kept) { (void)kept.conversations.take(one.id.id); });
  }
  void on(const change::presence_changed& one) {
    this->in_account(one.account, [&](account& kept) {
      const auto found = kept.presences.find(one.contact);
      if (found == kept.presences.end() || found->second != one.now) {
        kept.presences.insert_or_assign(one.contact, one.now);
        ++kept.presence_revision;
      }
    });
  }
  // Reactions come before the message they are on is here (it is further
  // back, or in a thread not loaded): kept until it comes, then put on it.
  // Dropped, they were lost for good -- the event seen in the history, the
  // message without it.
  std::map<std::pair<conversation_id, std::string>, std::vector<change::reaction_changed>> waiting_reactions_;
  static constexpr std::size_t kReactionsWaiting = 2000;
  // Which window of a chat's history its timeline holds: moved each time
  // another is put in its place -- one opened around a message, its history
  // let go to its newest (trim). A page of history asked for the one before
  // and come after is not taken: put in by its time, it went over the new
  // window's top, a gap hidden under it -- likelier where pages are slow to
  // come (a slow board).
  [[nodiscard]] bool stale_page(const conversation_id& in, std::uint64_t generation) const {
    return generation != 0 && generation != this->window_generation(in) + 1;
  }
  void on(const change::message_added& one) {
    const bool stale = spl::visit(spl::overloaded{[&](const placement::at_start& page) { return this->stale_page(one.message.in, page.generation); },
                                                  [](const auto&) { return false; }},
                                  one.where);
    if (stale)
      return;
    this->add_message(one);
    if (one.message.id.empty())
      return;
    if (const auto waiting = waiting_reactions_.find({one.message.in, one.message.id}); waiting != waiting_reactions_.end()) {
      const auto held = std::move(waiting->second);
      waiting_reactions_.erase(waiting);
      for (const change::reaction_changed& reaction : held)
        this->on(reaction);
    }
  }
  // What is left of a deleted message where only that it was is shown: one
  // the user deleted -- gone from it -- or the server's emptied copy. Shown as
  // "Message deleted" where it was (a tester's: their own deleted showed
  // nothing at all, the setting on).
  // Deleted by the user: what they deleted is gone. By anyone else -- its
  // own sender, a moderator, a removal -- it is kept whole, as it was (the
  // user). Where who did it is not known, the user's own message is taken as
  // deleted by them, another's as not.
  [[nodiscard]] static bool deleted_by_user(const message& one, const std::optional<std::string>& by, const std::string& user) {
    return by ? *by == user : one.outgoing;
  }
  static void emptied(message& one) {
    one.body = {};
    one.versions.clear();
    one.edited = false;
    one.attachment.reset();
    one.album.clear();
    one.sticker = false;
    one.forwarded.reset();
  }
  void add_message(const change::message_added& one) {
    // A deleted one -- read back from the disk, or the server's copy -- only
    // where deleted messages are shown.
    if (one.message.redacted && !show_deleted && !show_removals)
      return;
    if (one.message.redacted) {
      // One held whole: marked, as a deletion told live would -- not replaced
      // by the server's emptied copy; the user's own emptied.
      bool held = false;
      this->in_chat(one.message.in, [&](conversation& where) {
        if (message* kept = message_in(where, one.message.id)) {
          held = true;
          kept->redacted = true;
          kept->redacted_by = one.message.redacted_by;
          kept->redacted_reason = one.message.redacted_reason;
          if (!show_deleted || deleted_by_user(*kept, kept->redacted_by, one.message.in.account.address))
            emptied(*kept);
          in_latest(where, one.message.id, [&](message& latest) {
            latest.redacted = true;
            latest.redacted_by = one.message.redacted_by;
            latest.redacted_reason = one.message.redacted_reason;
            if (!show_deleted || deleted_by_user(latest, latest.redacted_by, one.message.in.account.address))
              emptied(latest);
          });
        }
      });
      if (held)
        return;
    }
    if (one.message.redacted && one.message.outgoing) {
      auto placeholder = one;
      emptied(placeholder.message);
      this->in_chat(one.message.in, [&](conversation& where) { this->add_to(where, std::move(placeholder)); });
      return;
    }
    this->in_chat(one.message.in, [&](conversation& where) {
      auto merged = one;
      if (const auto quoted = where.quoted.find(one.message.id); quoted != where.quoted.end()) {
        for (const auto& [key, who] : quoted->second.reactions)
          merged.message.reactions[key].insert(who.begin(), who.end());
        for (const auto& event : quoted->second.reaction_events)
          if (!std::ranges::contains(merged.message.reaction_events, event)) merged.message.reaction_events.push_back(event);
      }
      this->add_to(where, std::move(merged));
    });
  }
  static bool pending(const message& one) {
    return spl::visit(spl::overloaded{[](const delivery::sending&) { return true; }, [](const auto&) { return false; }},
                      one.delivery);
  }
  static auto ordered_at(const message& one) {
    return one.local_order.value_or(one.at);
  }
  static bool message_before(const message& a, const message& b) {
    return ordered_at(a) < ordered_at(b);
  }
  // One's own echo, and whatever comes live: after what is there already,
  // whatever its time says. The live order is the server's (the order a sync
  // gives); a timestamp is the sender's server's clock, and a server a
  // minute ahead put its messages below one sent after them -- one's own
  // shown above what was there before it (the user's).
  // But not one that comes late: a message sent long before the last shown
  // and only now come -- from a server that was slow to send it, or one
  // answered and so known elsewhere first -- is put where its time is, as
  // Telegram's is; at the end, a 14:28 stood after 16:19 (the user's).
  // Late is more than a clock is ever off by.
  static constexpr auto kLate = std::chrono::minutes(5);
  template <std::ranges::bidirectional_range Messages>
    requires std::ranges::common_range<Messages>
  static void place_local(message& one, const Messages& messages, bool live) {
    if (std::ranges::empty(messages)) {
      if (pending(one) || live)
        one.local_order = one.at;
      return;
    }
    const auto last = ordered_at(*std::ranges::prev(std::ranges::end(messages)));
    if (pending(one) || (live && one.at + kLate >= last))
      one.local_order = std::max(one.at, last);
  }
  void add_to(conversation& where, change::message_added one) {
    if (spl::visit(spl::overloaded{[&](const placement::in_window& window) { return this->refused(where.id, window.around); },
                                   [](const auto&) { return false; }},
                   one.where))
      return;
    const bool live = spl::visit(spl::overloaded{[](placement::at_end) { return true; }, [](const auto&) { return false; }}, one.where);
    // Come live: to the plugins' parts of the chat, that hear it (its
    // sender's typing ended, for one).
    if (live)
      parts_heard_message(where, one.message);
    if (message* kept = one.message.id.empty() ? nullptr : message_in(where, one.message.id)) {
      // Come again -- a page, the disk, a window around it: its reactions
      // kept, which what came may not carry.
      // Still on its way, or come live -- the server's copy of one's own
      // echo: where it stands. Its server's time does not move it back.
      if (pending(one.message) || live)
        one.message.local_order = kept->local_order.value_or(ordered_at(*kept));
      const bool moved = ordered_at(*kept) != ordered_at(one.message);
      auto reactions = std::move(kept->reactions);
      auto reaction_events = std::move(kept->reaction_events);
      // Its edits kept too, where what came knows fewer of them: the original
      // event read again -- a page back, the disk -- put its first text back
      // over the edited one as the chat was scrolled (a tester's).
      const bool keeps_edits = kept->edited && (!one.message.edited || one.message.versions.size() < kept->versions.size());
      std::optional<message> edited_copy;
      if (keeps_edits)
        edited_copy = *kept;
      *kept = one.message;
      if (edited_copy) {
        kept->body = std::move(edited_copy->body);
        kept->edited = true;
        kept->latest_edit_event = std::move(edited_copy->latest_edit_event);
        kept->versions = std::move(edited_copy->versions);
      }
      for (auto& [key, who] : reactions)
        kept->reactions[key].insert(who.begin(), who.end());
      for (auto& each : reaction_events)
        if (!std::ranges::contains(kept->reaction_events, each))
          kept->reaction_events.push_back(std::move(each));
      // What a plugin keeps aside (a thread's answers) is in time's order,
      // and one's own came first with this machine's time: its copy from the
      // server, stamped by the server, may belong elsewhere -- put there.
      // With a clock a minute behind, one's reply stood above the answer it
      // replied to.
      const bool aside = aside_of(where, one.message, [](auto&, std::vector<message>& list) { std::ranges::stable_sort(list, message_before); });
      if (!aside && moved)
        std::ranges::stable_sort(where.timeline, message_before);
      return;
    }
    // One a plugin keeps aside (a thread's answer): with its list, in time's
    // order, not in the timeline; the message it is about told of it.
    if (aside_of(where, one.message, [&](auto& part, std::vector<message>& list) {
          place_local(one.message, list, live);
          list.insert(std::ranges::upper_bound(list, one.message, message_before), one.message);
          using aside_defaults::aside_about;
          using aside_defaults::noted;
          if (const std::string* about = aside_about(part, one.message))
            if (message* told = about_of(where, *about))
              noted(part, *told, one.message, live);
        }))
      return;
    // In the timeline now: what was fetched for a quote is not needed.
    where.quoted.erase(one.message.id);
    // Keep a local echo after what was visible when it was sent, even if
    // this machine's clock is behind. Sending completion carries no server
    // timestamp and must not move it back into history.
    place_local(one.message, where.timeline, live);
    // Both history and live events use the same chronological insertion.
    // A linear search also tolerates clock-skewed entries from an older client;
    // upper_bound requires a sorted range. One paged back to goes before those
    // of its own time, as it was said before them -- after them, a page of an
    // archive that stamps whole seconds was put in back to front.
    const auto in_time = [&](bool paged_back = false) {
      auto& timeline = where.timeline;
      if (paged_back) {
        const auto at = std::ranges::find_if(timeline, [&](const message& said) { return !message_before(said, one.message); });
        timeline.insert(at, one.message);
        return;
      }
      if (timeline.empty() || !message_before(one.message, timeline.back())) {
        timeline.push_back(one.message);
        return;
      }
      const auto at = std::ranges::find_if(timeline, [&](const message& said) {
        return message_before(one.message, said);
      });
      timeline.insert(at, one.message);
    };
    spl::visit(spl::overloaded{[&](placement::at_end) {
                            if (!where.latest || !message_before(one.message, *where.latest))
                              where.latest = one.message;
                            // A window: kept aside -- the page forward may have
                            // been asked before it came, and come back without
                            // it; else it was lost from the chat open (a
                            // tester's: a message missing between two).
                            if (where.detached) {
                              constexpr std::size_t kKeptAside = 500;
                              if (where.came_detached.size() >= kKeptAside)
                                where.came_detached.erase(where.came_detached.begin());
                              where.came_detached.push_back(one.message);
                              return;
                            }
                            in_time();
                          },
                          [&](placement::at_start) { in_time(true); },
                          [&](placement::in_window) { in_time(); },
                          [&](placement::aside) {
                            // Held to a number: what nothing here quotes, and
                            // no plugin's part holds on to (a pin), goes
                            // first, then one more -- never all at once,
                            // which lost every quote shown, a second after
                            // it came, in a chat that quotes much.
                            constexpr std::size_t kQuotedKept = 500;
                            if (where.quoted.size() >= kQuotedKept) {
                              std::erase_if(where.quoted, [&](const auto& kept) {
                                return !parts_hold(where, kept.first) &&
                                       std::ranges::none_of(where.timeline, [&](const message& said) {
                                         return said.replies_to == kept.first;
                                       });
                              });
                              if (where.quoted.size() >= kQuotedKept)
                                where.quoted.erase(where.quoted.begin());
                            }
                            where.quoted.insert_or_assign(one.message.id, one.message);
                          }},
               one.where);
  }
  [[nodiscard]] bool refused(const conversation_id& in, const std::optional<std::string>& around) const {
    const auto found = windows_refused_.find(in);
    return around && found != windows_refused_.end() && found->second == *around;
  }
  void on(const change::window_opened& one) {
    if (this->refused(one.in, one.around))
      return;
    ++generations_[one.in];
    this->in_chat(one.in, [&](conversation& where) {
    where.timeline.clear();
    where.came_detached.clear();
    where.history_from = one.history_from;
    where.future_from = one.future_from;
    where.detached = one.future_from.has_value();
  });
  }
  void on(const change::window_extended& one) {
    this->in_chat(one.in, [&](conversation& where) {
    where.future_from = one.future_from;
    where.detached = one.future_from.has_value();
    // At the newest: what came meanwhile and no page brought, put in -- by
    // its time, where the pages did not put it already.
    if (!where.detached) {
      for (message& said : std::exchange(where.came_detached, {}))
        if (!message_in(where, said.id)) {
          const auto at = std::ranges::upper_bound(where.timeline, said, message_before);
          where.timeline.insert(at, std::move(said));
        }
    }
  });
  }
  void on(const change::message_encrypted& one) {
    this->in_chat(one.in, [&](conversation& where) {
    const auto mark = [&](message& kept) {
      kept.encrypted = true;
      kept.unverified = !one.verified;
      kept.unauthenticated = one.imported;
    };
    if (message* kept = message_in(where, one.id))
      mark(*kept);
    in_latest(where, one.id, mark);
  });
  }
  void on(const change::message_edited& one) {
    this->in_chat(one.in, [&](conversation& where) {
    if (message* kept = message_in(where, one.id)) {
      if ((one.by && *one.by != kept->sender) || (one.plain && kept->encrypted))
        return;
      // Keep each distinct edit event, including an edit with unchanged
      // text. A local optimistic edit has no event ID until its echo arrives.
      const bool changed = kept->body != one.now;
      const bool another_event = !one.event.empty() && one.event != kept->latest_edit_event &&
          (kept->versions.empty() || !kept->latest_edit_event.empty());
      if (changed || another_event) {
        const std::string previous = kept->versions.empty() ? kept->id : kept->latest_edit_event;
        kept->versions.push_back({kept->body, one.at != std::chrono::sys_time<std::chrono::milliseconds>{}
            ? one.at : std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()), previous});
      }
      kept->body = one.now;
      kept->edited = true;
      if (changed || !one.event.empty()) kept->latest_edit_event = one.event;
    }
    in_latest(where, one.id, [&](message& kept) {
      if ((one.by && *one.by != kept.sender) || (one.plain && kept.encrypted))
        return;
      kept.body = one.now;
      kept.edited = true;
      if (!one.event.empty()) kept.latest_edit_event = one.event;
    });
    // A mark on this edit -- a reaction some clients put on the edit, kept
    // before the edit was known: on the message it edited from now on.
    for (auto* marks : {&where.unread_reactions, &where.unread_mentions})
      std::ranges::transform(*marks, marks->begin(), [&](unread_mark mark) {
        if (!one.event.empty() && mark.target == one.event)
          mark.target = one.id;
        return mark;
      });
    // And the copy fetched aside for the replies quoting it: what they quote
    // is what it says now.
    if (const auto aside = where.quoted.find(one.id);
        aside != where.quoted.end() && (!one.by || *one.by == aside->second.sender) &&
        !(one.plain && aside->second.encrypted)) {
      aside->second.body = one.now;
      aside->second.edited = true;
      if (!one.event.empty()) aside->second.latest_edit_event = one.event;
    }
  });
  }
  // A message deleted: where deleted messages are kept, it stays where it
  // was with all it said and its time, marked -- someone else's; the user's
  // own, and every one where they are not kept, is taken out.
  void on(const change::message_redacted& one) {
    this->in_chat(one.in, [&](conversation& where) {
    // A mark on the event taken back -- a reaction to the user's own,
    // removed where the message it was on is not here to match it: gone too.
    for (auto* marks : {&where.unread_reactions, &where.unread_mentions})
      std::erase_if(*marks, [&](const unread_mark& mark) { return mark.event == one.id; });
    // Kept where deleted messages are shown, or their removals: whole where
    // deleted messages are shown and the user did not delete it; else
    // emptied -- who removed it and why said where it was.
    if (show_deleted || show_removals) {
      const auto mark = [&](message& kept) {
        kept.redacted = true;
        kept.redacted_by = one.by;
        kept.redacted_reason = one.reason;
        if (!show_deleted || deleted_by_user(kept, one.by, one.in.account.address))
          emptied(kept);
      };
      if (message* kept = message_in(where, one.id))
        mark(*kept);
      in_latest(where, one.id, mark);
      return;
    }
    std::erase_if(where.timeline, [&](const message& each) { return each.id == one.id; });
    each_aside_of(where, [&](std::vector<message>& list) { std::erase_if(list, [&](const message& each) { return each.id == one.id; }); });
    if (where.latest && where.latest->id == one.id)
      where.latest.reset();
  });
  }
  // A plugin's own: its part of the program's (mux.plugins.app) -- and,
  // where it says so, its part of a chat changed (applied_to(change, chat):
  // a room's threads listed, for one).
  template <plugin_change Change>
  void on(const Change&) {}
  template <chat_applied Change>
  void on(const Change& one) {
    this->in_chat(one.in, [&](conversation& where) { applied_to(one, where); });
  }
  // One its plugin says touches only the chat (Change::chat_only: who is
  // typing): the chat's timeline_revision not moved by it.
  template <quiet_chat_applied Change>
  void on(const Change& one) {
    this->in_chat_quietly(one.in, [&](conversation& where) { applied_to(one, where); });
  }
  void on(const change::message_acknowledged& one) {
    // An answer that finds no message -- not the one sent, not the server's
    // copy -- said: a message left "sending" while its answer came.
    bool chat_found = false, matched = false;
    this->in_chat(one.in, [&](conversation& where) {
    chat_found = true;
    matched = message_in(where, one.local_id) || message_in(where, one.id) ||
              (where.latest && (where.latest->id == one.local_id || where.latest->id == one.id));
    in_latest(where, one.local_id, [&](message& kept) {
      kept.id = one.id;
      kept.delivery = delivery::sent{};
    });
    if (message_in(where, one.id)) {
      std::erase_if(where.timeline, [&](const message& kept) { return kept.id == one.local_id; });
      each_aside_of(where, [&](std::vector<message>& list) { std::erase_if(list, [&](const message& kept) { return kept.id == one.local_id; }); });
      return;
    }
    if (message* kept = message_in(where, one.local_id)) {
      kept->id = one.id;
      kept->delivery = delivery::sent{};
    }
  });
    if (!matched)
      log_line(one.in.account.address, std::format("send {}: acknowledged as {}, but no message here is it{}", one.local_id, one.id,
                                                   chat_found ? "" : " (no such chat)"));
  }
  void on(const change::delivery_changed& one) {
    // Already so -- a message said sent again, or nothing here it is about:
    // the chat not touched (each moved its revision, the chat made again).
    // Looked for where it is changed: the timeline and what a plugin keeps
    // aside (a thread's answer), and the newest kept.
    if (const conversation* held = this->chat_in(one.in)) {
      const message* found = held_message_in(*held, one.id, held_in{});
      const bool held_same = found == nullptr || found->delivery == one.now;
      const bool latest_same = !held->latest || held->latest->id != one.id || held->latest->delivery == one.now;
      if (held_same && latest_same)
        return;
    }
    this->in_chat(one.in, [&](conversation& where) {
    if (message* kept = message_in(where, one.id)) {
      kept->delivery = one.now;
    }
    in_latest(where, one.id, [&](message& kept) { kept.delivery = one.now; });
  });
  }
  void on(const change::message_discarded& one) {
    this->in_chat(one.in, [&](conversation& where) {
    std::erase_if(where.timeline, [&](const message& each) { return each.id == one.id; });
    if (where.latest && where.latest->id == one.id)
      where.latest.reset();
  });
  }
  // A reaction's message: wherever the chat holds one -- a thread's answer
  // and a quote too. Looked for the same way to decide whether it changes
  // the chat as to change it.
  static constexpr held_in kReactionTargets{.quoted = true};
  static message* reaction_target(conversation& where, std::string_view id) { return held_message_in(where, id, kReactionTargets); }
  // A reaction's message as the chat holds it, without changing the chat.
  [[nodiscard]] static const message* held_target(const conversation& where, std::string_view id) {
    return held_message_in(where, id, kReactionTargets);
  }
  void on(const change::reaction_changed& one) {
    // Nothing of the chat changes -- its message not here yet (kept waiting,
    // beside the chat), or the same reaction again -- the chat not touched:
    // each moved its revision, the chat made again for nothing.
    if (const conversation* held = this->chat_in(one.in)) {
      const message* target = held_target(*held, one.id);
      if (target == nullptr) {
        auto& waiting = waiting_reactions_[{one.in, one.id}];
        if (one.added) {
          if (waiting.size() < kReactionsWaiting)
            waiting.push_back(one);
        } else {
          std::erase_if(waiting, [&](const change::reaction_changed& each) { return each.key == one.key && each.who == one.who; });
        }
        return;
      }
      const auto already = target->reactions.find(one.key);
      const bool there = already != target->reactions.end() && already->second.contains(one.who);
      const bool event_there = one.event.empty() || std::ranges::any_of(target->reaction_events, [&](const message::reaction_event& each) {
                                 return each.event == one.event && each.key == one.key && each.who == one.who;
                               });
      if (one.added ? there && event_there : !there && already == target->reactions.end())
        return;
    }
    this->in_chat(one.in, [&](conversation& where) {
    if (reaction_target(where, one.id) == nullptr) {
      auto& waiting = waiting_reactions_[{one.in, one.id}];
      if (one.added) {
        if (waiting.size() < kReactionsWaiting)
          waiting.push_back(one);
      } else {
        std::erase_if(waiting, [&](const change::reaction_changed& each) { return each.key == one.key && each.who == one.who; });
      }
      return;
    }
    if (message* kept = reaction_target(where, one.id)) {
      auto& who = kept->reactions[one.key];
      // Taken back: its mark too -- a reaction changed for another was
      // counted twice by the heart, the one taken back still in it.
      if (!one.added)
        for (const message::reaction_event& each : kept->reaction_events)
          if (each.key == one.key && each.who == one.who)
            std::erase_if(where.unread_reactions, [&](const unread_mark& mark) { return mark.event == each.event; });
      std::erase_if(kept->reaction_events, [&](const message::reaction_event& each) {
        return each.key == one.key && each.who == one.who;
      });
      if (one.added) {
        who.insert(one.who);
        if (!one.event.empty())
          kept->reaction_events.push_back({one.event, one.key, one.who, one.at, one.shortcode});
        // Another's reaction to the user's own, as it happened: for them.
        if (one.live && kept->outgoing && one.who != one.in.account.address && !one.event.empty())
          keep_mark(where, where.unread_reactions, {one.event, one.id, one.at});
      } else {
        who.erase(one.who);
        if (who.empty())
          kept->reactions.erase(one.key);
      }
    }
  });
  }
  // Marks kept to a number, the oldest going first: a flood of them cannot
  // grow a chat without end.
  static constexpr std::size_t kMarksKept = 500;
  static void keep_mark(const conversation& where, std::vector<unread_mark>& marks, unread_mark one) {
    if (std::ranges::contains(marks, one.event, &unread_mark::event) || std::ranges::contains(where.seen_marks, one.event))
      return;
    marks.push_back(std::move(one));
    if (marks.size() > kMarksKept)
      marks.erase(marks.begin());
  }
  void on(const change::mentioned& one) {
    this->in_chat(one.in, [&](conversation& where) {
    keep_mark(where, where.unread_mentions, {one.event, one.event, one.at});
  });
  }
  static void mark_seen(conversation& where, const std::string& event) {
    if (std::ranges::contains(where.seen_marks, event))
      return;
    where.seen_marks.push_back(event);
    if (where.seen_marks.size() > kMarksKept)
      where.seen_marks.erase(where.seen_marks.begin());
  }
  void on(const change::marks_seen& one) {
    this->in_chat(one.in, [&](conversation& where) {
    for (const std::string& event : one.events)
      mark_seen(where, event);
    // Seen is seen, whichever came first: a mention caught up from the
    // server before the kept ones were read back is let go here, not left
    // unread because the seen list was not in yet.
    const auto seen = [&](const unread_mark& mark) { return std::ranges::contains(where.seen_marks, mark.event); };
    std::erase_if(where.unread_mentions, seen);
    std::erase_if(where.unread_reactions, seen);
  });
  }
  void on(const change::directory_listed&) {}  // the window's: the Explore dialog
  void on(const change::people_found&) {}  // the window's: the Start chat dialog
  void on(const change::profile_saved& one) {
    this->in_account(one.by, [&](account& kept) { ++kept.profile_result; kept.profile_error = one.error; });
  }
  void on(const change::profile_found& one) {
    this->in_account(one.by, [&](account& kept) {
      auto& profile = kept.profiles[one.user];
      profile.name = one.name; profile.avatar = one.avatar;
      if (one.details) profile.details = *one.details;
    });
  }
  void on(const change::refused&) {}  // the window's: a notice
  void on(const change::trust_changed& one) {
    trust_.insert_or_assign({one.by, one.user}, one.now);
    ++trust_revision_;
  }
  std::uint64_t trust_revision_ = 0;
  void on(const change::devices_listed& one) {
    devices_.insert_or_assign({one.by, one.user}, one.devices);
    ++trust_revision_;
  }
  std::map<std::pair<account_id, std::string>, std::vector<change::device_view>> devices_;
  std::map<std::pair<account_id, std::string>, trust_t> trust_;
  void on(const change::notice&) {}
  void on(const change::reacted_to_mine& one) {
    this->in_chat(one.in, [&](conversation& where) {
    // On an edit: on the message it edited, which is what the timeline
    // shows -- the edit has no row, and a jump to it looked for ever.
    const message* edited = edited_by(where, one.target);
    keep_mark(where, where.unread_reactions, {one.event, edited ? edited->id : one.target, one.at});
  });
  }
  void on(const change::marks_shown& one) {
    this->in_chat(one.in, [&](conversation& where) {
    const auto shown = [&](const unread_mark& mark) { return std::ranges::contains(one.shown, mark.target); };
    for (const auto* marks : {&where.unread_mentions, &where.unread_reactions})
      for (const unread_mark& mark : *marks)
        if (shown(mark))
          mark_seen(where, mark.event);
    std::erase_if(where.unread_mentions, shown);
    std::erase_if(where.unread_reactions, shown);
  });
  }
  void on(const change::mark_taken& one) {
    this->in_chat(one.in, [&](conversation& where) {
    auto& marks = spl::visit(spl::overloaded{[&](mark_kind::mention) -> std::vector<unread_mark>& { return where.unread_mentions; },
                                        [&](mark_kind::reaction) -> std::vector<unread_mark>& { return where.unread_reactions; }},
                             one.kind);
    if (one.event) {
      mark_seen(where, *one.event);
      std::erase_if(marks, [&](const unread_mark& mark) { return mark.event == *one.event; });
    } else if (!marks.empty()) {
      mark_seen(where, marks.front().event);
      marks.erase(marks.begin());
    }
  });
  }
  void on(const change::history_position& one) {
    if (this->stale_page(one.in, one.generation))
      return;
    this->in_chat(one.in, [&](conversation& where) { where.history_from = one.from; });
  }
  // Where the chat held nothing before the sync's messages, their gap is
  // what its oldest pages back from; else it is a gap in the middle (the
  // history part marks it), and the chat's own token stays -- and a window
  // of the history away from the newest keeps its own.
  void on(const change::sync_gap& one) {
    this->in_chat(one.in, [&](conversation& where) {
      if (where.timeline.empty() && !where.detached)
        where.history_from = one.from;
    });
  }
  // Told to whoever asked (a command): nothing of the model.
  void on(const change::message_found_at&) {}
  void on(const change::event_missing& one) {
    this->in_chat(one.in, [&](conversation& where) {
    for (auto* marks : {&where.unread_mentions, &where.unread_reactions})
      for (const unread_mark& gone : *marks)
        if (gone.target == one.id && !std::ranges::contains(where.seen_marks, gone.event))
          where.seen_marks.push_back(gone.event);
    for (auto* marks : {&where.unread_mentions, &where.unread_reactions})
      std::erase_if(*marks, [&](const unread_mark& mark) { return mark.target == one.id; });
  });
  }
  void on(const change::members_changed& one) {
    // The same members and knocks as held -- a sync sends a room's again --
    // nothing moved: the chat not touched, its rows not made again.
    if (const conversation* held = this->chat_in(one.in);
        held != nullptr && same_value(held->members, one.members) && same_value(held->knocking, one.knocking))
      return;
    this->in_chat(one.in, [&](conversation& where) {
    // To the plugins' parts of the chat, that hear who is in it now, and
    // who was (one who left types no more, for one).
    parts_heard_members(where, where.members, one.members);
    where.members = one.members;
    where.knocking = one.knocking;
    ++where.members_revision;
  });
  }
  void on(const change::avatar_loaded&) {}  // the window's to show, not the model's
  void on(const change::notifications_changed&) {}
  void on(const change::protocol_state_changed&) {}  // the window's: what it offers
  // A protocol's own change: what its changed_in(model, change) makes of the
  // model, found by ADL -- nothing by default (the window's, then).
  template <protocol_change Change>
  void on(const Change& one) {
    using model_defaults::changed_in;
    // In an edit of the whole: what the protocol changes is changed there.
    (void)chats_.apply(skiff::model::edit(skiff::model::placeOf<chats_root, chats_root>(), [&](chats_root& root) {
      editing_ = &root;
      changed_in(*this, one);
      editing_ = nullptr;
    }));
  }
  void on(const change::media_progress&) {}  // the window's too
  void on(const change::room_created&) {}    // the program's: it shows it
  void on(const change::room_previewed&) {}  // the window's: the room's card
  void on(const change::preview_loaded& one) { previews.insert_or_assign(one.url, one.preview); }
  // The user's own position, from another device (or this one's, echoed):
  // where it is past the position kept here -- or there is none -- the
  // position moves on to it. Never back: a receipt older than what was read
  // here.
  // Whether a position read up to is past the one the chat keeps.
  [[nodiscard]] static bool read_past(const conversation& kept, const std::string& event) {
    const auto place = [&](const std::string& id) { return std::ranges::find(kept.timeline, id, &message::id); };
    const auto theirs = place(event);
    return !kept.read_up_to ||
           (theirs != kept.timeline.end() && (place(*kept.read_up_to) != kept.timeline.end() && theirs > place(*kept.read_up_to)));
  }
  void on(const change::read_marker& one) {
    // Not past what is kept -- a receipt older, or the same again: the chat
    // not touched (each moved its revision, the chat made again for nothing).
    if (const conversation* held = this->chat_in(one.in); held != nullptr && !read_past(*held, one.event))
      return;
    this->in_chat(one.in, [&](conversation& kept) {
      if (read_past(kept, one.event))
        kept.read_up_to = one.event;
    });
  }

  chats_model chats_;
  // The root being changed by a protocol's own change, while it is.
  chats_root* editing_ = nullptr;
  std::uint64_t read_tick_ = 0;
  std::map<conversation_id, std::string> windows_refused_;
  // Each chat's window's generation (window_generation).
  std::map<conversation_id, std::uint64_t> generations_;
};

// Changes from the network's thread to the UI's: pushed on one, taken all
// at once on the other. `notify` is called after a push -- for the UI to
// wake its event loop (an SDL user event), so that nothing polls.
template <class Notify>
class mailbox {
 public:
  explicit mailbox(Notify notify = {}) : notify_(std::move(notify)) {}

  void push(change_t one) {
    {
      std::lock_guard held(lock_);
      pending_.push_back(std::move(one));
    }
    notify_();
  }

  std::vector<change_t> take() {
    std::lock_guard held(lock_);
    return std::exchange(pending_, {});
  }

 private:
  std::mutex lock_;
  std::vector<change_t> pending_;
  Notify notify_;
};

}  // namespace mux

// Made once (src/model_chats.cc): an edit's end of batch -- the model's reactions and
// its change log, a walk over the whole root's type -- was made again in
// every unit that edited this model. In a named module, members defined in a
// class are not implicitly inline: the other units call it.
// (Its end of batch alone, not the whole class: clang 23 crashed making the
// class's constexpr constructor in an explicit instantiation of it.)
extern template void skiff::model::Model<mux::chats_root, mux::chats_reactions>::endBatch();
