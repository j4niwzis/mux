// SPDX-License-Identifier: AGPL-3.0-only
// mux.proto.matrix.client:account -- A Matrix account: the class, its state and what it does, declared.
export module mux.proto.matrix.client:account;

import std;
import splice;
import knot;
import loom.api;
import loom.ev;
import loom.state;
import loom.cs.joining;
import loom.cs.sliding_sync;
import mux.vault;
import loom.cs.leaving;
import loom.cs.login;
import loom.cs.message_pagination;
import loom.cs.receipts;
import loom.cs.redaction;
import loom.cs.room_send;
import loom.cs.rooms;
import loom.cs.room_upgrades;
import loom.cs.knocking;
import loom.cs.create_room;
import loom.cs.account_data;
import loom.cs.sync;
import loom.cs.typing;
import loom.cs.wellknown;
import mux.config;
import mux.core;
import mux.composition;
import mux.logic.formatting;
import mux.proto.matrix.requests;
import mux.http;
import mux.net;
export import :names;

export namespace mux::contract {
// What a plugin hears of a Matrix account's events (mux.plugins.matrix).
struct matrix_events {};
}  // namespace mux::contract

export namespace mux::proto::matrix::client {

// What an event's content says it relates to, kept out of the ciphertext
// where it is encrypted (an event a plugin writes whole).
struct relation_said {
  std::optional<knot::raw> relates_to;
  friend consteval auto json_schema(knot::type<relation_said>) {
    return knot::schema<relation_said>().member<"relates_to">(knot::key("m.relates_to"));
  }
};
// A file sealed before its upload, where encryption seals it: its
// ciphertext, and the number its opening is kept under (seal_media).
struct sealed_media {
  std::string ciphertext;
  std::uint64_t seal = 0;
};
// A message's file, as the event names it (an EncryptedFile).
using message_file_t = std::remove_cvref_t<decltype(*std::declval<const loom::ev::m_room_message_content_t&>().file)>;

// Joined ancestors only, in breadth-first order. A removed relation has no
// via servers; visited rooms make cycles and diamonds harmless. A space's
// child relation also covers rooms that do not publish a reciprocal parent.
inline std::vector<std::string> pack_rooms(const loom::client::state& all, const loom::client::joined_room& room) {
  const auto first = std::ranges::find_if(all.joined, [&](const auto& one) { return &one.second == &room; });
  if (first == all.joined.end())
    return {};
  std::vector<std::string> rooms{first->first};
  std::set<std::string> visited{first->first};
  for (std::size_t at = 0; at < rooms.size(); ++at) {
    const std::string current = rooms[at];
    const auto add = [&](const std::string& id) {
      if (all.joined.contains(id) && visited.insert(id).second)
        rooms.push_back(id); // the graph's work queue, not a conversion
    };
    for (const auto& event : all.joined.at(current).state.events) {
      spl::visit(spl::overloaded{
          [&](const loom::ev::m_space_parent_content_t& parent) { if (!parent.via.empty()) add(event.first.second); },
          [](const auto&) {}}, event.second.content.data());
    }
    for (const auto& candidate : all.joined) {
      if (!candidate.second.state.is_space())
        continue;
      const bool parent = std::ranges::any_of(candidate.second.state.events, [&](const auto& event) {
        return event.first.second == current && spl::visit(spl::overloaded{
            [](const loom::ev::m_space_child_content_t& child) { return !child.via.empty(); },
            [](const auto&) { return false; }}, event.second.content.data());
      });
      if (parent)
        add(candidate.first);
    }
  }
  return rooms;
}

// What mux reads of the secrets asked of it, by their names: read once,
// where the name comes in, into a kind -- its own, or any other, passed over.
namespace own_secret {
struct mentions_key {};  // net.mux.mentions_key: what read mentions are sealed under
struct other {};
}  // namespace own_secret
using own_secret_t = spl::variant<own_secret::mentions_key, own_secret::other>;
[[nodiscard]] inline own_secret_t own_secret_of(std::string_view name) {
  struct named {
    std::string_view name;
    own_secret_t kind;
  };
  static const std::array<named, 1> kKinds{{{"net.mux.mentions_key", own_secret::mentions_key{}}}};
  const auto found = std::ranges::find(kKinds, name, &named::name);
  return found != kKinds.end() ? found->kind : own_secret_t{own_secret::other{}};
}

struct failure {
  std::optional<loom::error> server;
  std::string network;
  // Never empty: a reply that is not a Matrix error -- a proxy's 502 with a
  // page of HTML, a body cut off, nothing at all -- has no errcode nor
  // message, and was said as nothing ("sync failed: ", "Reconnecting: "):
  // its status said then, or that nothing came.
  std::string said() const {
    if (server) {
      if (!server->errcode.empty())
        return server->errcode + (server->message.empty() ? "" : ": " + server->message);
      if (!server->message.empty())
        return server->message;
      return server->status != 0 ? std::format("the server answered {} with no reason", server->status)
                                 : std::string("the server's answer could not be read");
    }
    return network.empty() ? std::string("the connection failed with no reason") : network;
  }
};

// What is refused in the clear, thrown: the room, the message's id here (its
// transaction) and why. Out of the account template, its destructor its key
// function: as a member of the template, its vtable and type information
// were made nowhere, and the link failed.
struct plaintext_refused : std::runtime_error {
  conversation_id in;
  std::string local;
  plaintext_refused(conversation_id room, std::string txn,
                    std::string why = "Not sent: this room is end-to-end encrypted, and nothing goes into it in the clear.")
      : std::runtime_error(std::move(why)), in(std::move(room)), local(std::move(txn)) {}
  plaintext_refused(const plaintext_refused&) = default;
  plaintext_refused& operator=(const plaintext_refused&) = default;
  ~plaintext_refused() override;
};
plaintext_refused::~plaintext_refused() = default;

// Whether an event placed so is news: come at the end, not from history.
[[nodiscard]] bool placed_as_news(const placement_t& where) {
  return spl::visit(spl::overloaded{[](placement::at_end) { return true; }, [](const auto&) { return false; }}, where);
}

// What a plugin hears of the account's events -- matrix_heard(contract::
// matrix_events, type_tag<its feature>, the content, what is known of it),
// found by ADL where the account is made -- and whether the event is then
// a line of its own in the timeline.
namespace heard {
struct line {
  // Human-readable action following the sender's display name. Empty keeps
  // the account's usual service-event rendering.
  std::string text;
};
struct quiet {};
}  // namespace heard
using heard_t = spl::variant<heard::line, heard::quiet>;
template <class Plugin, class Content, class Heard>
concept hears = requires(const Content& content, Heard& what) {
  { matrix_heard(contract::matrix_events{}, type_tag<Plugin>{}, content, what) } -> std::convertible_to<heard_t>;
};
// What a plugin makes of a message the account made of an event: its part
// of it filled -- matrix_message_made(contract::matrix_events, type_tag<its
// feature>, the event, what it relates to where it says, whether the room
// is encrypted, the message) -- found by ADL where the account is made.
// A thread's answer's root, and a root's summary, for one.
using relates_t = loom::ev::m_room_message_content_t::m_relates_to_t;
template <class Plugin>
concept makes_messages = requires(const loom::ev::timeline_event& one, const std::optional<relates_t>& relates, message& made) {
  matrix_message_made(contract::matrix_events{}, type_tag<Plugin>{}, one, relates, true, made);
};
// What a plugin makes of a room's ephemeral events, as a sync brings them --
// matrix_ephemeral(contract::matrix_events, type_tag<its feature>, the room,
// its events, the account), found by ADL where the account is made -- told
// to the program as the plugin's own changes (the account's tell_program):
// others' read receipts, for one.
template <class Plugin, class Events, class Account>
concept hears_ephemeral = requires(const conversation_id& in, const Events& events, Account& account) {
  matrix_ephemeral(contract::matrix_events{}, type_tag<Plugin>{}, in, events, account);
};
// What a plugin makes of a joined room's state, as a sync brings it --
// matrix_room(contract::matrix_events, type_tag<its feature>, the room, the
// room as synced, the account), found by ADL where the account is made --
// told to the program as the plugin's own changes: the pinned, for one.
template <class Plugin, class Room, class Account>
concept hears_rooms = requires(const conversation_id& in, const Room& kept, Account& account) {
  matrix_room(contract::matrix_events{}, type_tag<Plugin>{}, in, kept, account);
};
// The plugins an account's sink serves (the program's, mux::app::
// post_change's); none for any other.
template <class Sink>
struct heard_plugins {
  using type = plugin_list<>;
};
template <class Sink>
  requires requires { typename Sink::plugins; }
struct heard_plugins<Sink> {
  using type = typename Sink::plugins;
};

// The account as it is made: this one, or the one a plugin makes over it
// (contract::matrix_account) -- end-to-end encryption's, src/plugins/
// encryption -- found by ADL on the plugin's feature, matrix_account_made(
// contract, type_tag<feature>, type_tag<Sink>) -> std::type_identity<it>.
// The account reaches it through whole(), a static_cast: no virtual call.
template <class Sink>
class account;
template <class Sink, class Makers>
struct account_made;
template <class Sink>
struct account_made<Sink, plugin_list<>> {
  using type = account<Sink>;
};
template <class Sink, class Maker>
struct account_made<Sink, plugin_list<Maker>> {
  using type = typename decltype(matrix_account_made(contract::matrix_account{}, type_tag<Maker>{}, type_tag<Sink>{}))::type;
};
template <class Sink>
using account_of =
    typename account_made<Sink, composition::providers<contract::matrix_account, typename heard_plugins<Sink>::type>>::type;

// What is typed, as HTML: read as markup by the plugin that reads it
// (contract::text_markup: Markdown, the markdown plugin's) -- found by ADL
// where the account is made -- else the field's runs alone.
inline std::optional<std::string> written_html_by(plugin_list<>, std::string_view text, const std::vector<logic::html_run>& runs) {
  return logic::runs_html(text, runs);
}
template <class Markup>
std::optional<std::string> written_html_by(plugin_list<Markup>, std::string_view text, const std::vector<logic::html_run>& runs) {
  return markup_html(contract::text_markup{}, type_tag<Markup>{}, text, runs);
}
template <class Plugins>
std::optional<std::string> written_html(std::string_view text, const std::vector<logic::html_run>& runs = {}) {
  return written_html_by(composition::providers<contract::text_markup, Plugins>{}, text, runs);
}

// A message shown as being sent: marked not sent where its fiber ends
// before the server's answer is told -- by anything at all. Only a refusal
// was caught on the way, and anything else that ended the fiber left the
// message "sending" for good. Settled once its answer is told.
// At namespace scope, an aggregate on the sink: as a class nested in the
// account template, its members were taken for the explicit instantiation's
// and made nowhere -- the link failed (as for placed_as_news).
template <class Sink>
struct unsent {
  Sink& sink;
  conversation_id in;
  std::string local;
  bool settled = false;
  ~unsent() {
    if (!settled)
      sink(change::delivery_changed{in, local, delivery::failed{}});
  }
};

template <class Sink>
class account {
 public:
  account(net::loop& loop, net::tls& tls, settings how, Sink sink)
      : loop_(&loop), tls_(&tls), how_(std::move(how)), sink_(std::move(sink)) {
    // Displayed history lives in the message store. The protocol only needs
    // a short suffix for gap detection and reaction sender lookup.
    state_.timeline_limit = 20;
    id_ = account_id{protocol::matrix{}, how_.user_id};
    const auto colon = how_.user_id.find(':');
    localpart_ = how_.user_id.substr(how_.user_id.starts_with('@') ? 1 : 0,
                                     colon == std::string::npos ? std::string::npos : colon - 1);
    server_name_ = colon == std::string::npos ? std::string() : how_.user_id.substr(colon + 1);
  }
  account(const account&) = delete;
  account& operator=(const account&) = delete;

  const account_id& id() const noexcept;

  void start();

  void stop();

  // A read receipt for an event of a room: the people in it see how far this
  // account has read.
  void mark_read(std::string room, std::string event);

  // UnifiedPush's endpoint, given to the server as an http pusher -- through
  // the endpoint's own Matrix gateway where its push server has one -- once
  // logged in; none: forgotten here (the distributor drops it, and the
  // gateway refuses the server from then on).
  void set_notifications(std::optional<std::string> room, mux::notification_choices choices, mux::notification_choices effective);
  void receive_notifications(const loom::ev::account_data_event& event);
  void flush_notifications();
  bool save_notifications(std::optional<std::string> room, mux::notification_choices choices, mux::notification_choices effective);
  struct notification_edit {
    mux::notification_choices own, effective;
    std::uint64_t revision;
    unsigned failures = 0;
    std::chrono::steady_clock::time_point retry_at{};
  };
  std::map<std::optional<std::string>, notification_edit> pending_notifications_;
  std::uint64_t notification_revision_ = 0;
  bool notifications_busy_ = false;
  std::set<std::string> notification_rooms_;
  void set_pusher(std::optional<std::string> endpoint);
  // A push come: the long poll cut short, and the sync gone again at once.
  void sync_now();

  // Older messages of a room, paged back from `from`: before the rest, and
  // where to page back from next -- nothing where the beginning is reached.
  // `generation`: the window it is asked for, said with its page
  // (placement::at_start::generation); 0, untagged.
  void load_older(std::string room, std::string from, std::uint64_t generation = 0);
  // Older history from before an event, where no token is held for the
  // room: the token before it asked of the room's /context, then paged back
  // from there as load_older does.
  void load_older_before(std::string room, std::string event);
  // The first message of a room from `at` (milliseconds since the epoch)
  // on: said as change::message_found_at.
  void find_message_at(std::string room, std::int64_t at);
  // A window of a room's history around a message (/context), in place of
  // its timeline; and a window paged forward, to the newest.
  void load_context(std::string room, std::string target);
  // A message a reply quotes, fetched on its own, beside the timeline.
  void fetch_quoted(std::string room, std::string target);
  // Something done to a room by one allowed to: its state set, or someone
  // let in or sent out.
  void manage(std::string room, room_action_t action);
  // What Matrix changes of a room beyond that: rules, levels, encryption, version.
  void change_room(std::string room, proto::matrix::room_change_t change);
  void fetch_room_settings(std::string room);
  void upload_room_avatar(std::string room, std::string bytes, std::string name, std::string mime);
  // Messages sent on to another room in order: their content as it is -- a picture's
  // or a file's URL with it, so nothing is uploaded again -- less what tied
  // it to its own room (the reply it was).
  void forward(std::string from, std::vector<forward_source> events, std::string to);
  // A room made: a direct chat with someone -- written into m.direct, as
  // other clients know it is one -- or a group, private, with a name.
  void create_direct(std::string user);
  void create_group(std::string name);
  // A link's preview, as the homeserver makes it.
  void fetch_preview(std::string url);
  // A server's public directory searched -- the account's own where none is
  // named -- for what matches, all of it where nothing is asked.
  void search_directory(std::string server, std::string query, std::optional<std::string> since = std::nullopt);
  // The room being read, for the sliding sync to follow apart; none, none.
  void follow(std::optional<std::string> room) { followed_room_ = std::move(room); }
  // What a space holds -- its rooms and spaces, joined or not -- as its
  // server's hierarchy lists them, a level down.
  void explore_space(std::string room);
  // A room made, as Element's Create room makes one: named, about
  // something, public -- with an address -- or private.
  void create_room(std::string name, std::string topic, bool open, std::string alias, bool federate = true,
                   bool encrypted = false, mux::room_place place = {});
  // A picture's caption edited: the picture kept, its caption the text.
  void edit_caption(std::string room, std::string event, std::string caption, mux::attachment picture);
  // Packs of custom emoji and stickers (MSC2545): a room's, or one's own
  // where none is named, listed to edit; one saved, or a room's taken away;
  // an image uploaded for one.
  // The user directory searched: people_found for what was asked.
  void search_people(std::string term);
  // Room keys sent only to verified sessions, or not: the account's choice.
  void set_only_verified(bool on);
  // A room's gap since the last sync, from where the sync left it back to
  // the event it had last: its events put in the timeline by their time --
  // between what was there and what the sync brought, where nothing pages
  // back to them -- and read for mentions of the user and reactions to
  // theirs. At most ten pages; past that, the gap is the history's.
  void catch_up(std::string room, std::string from, std::string until);
  // A room not joined, as its server tells of it, before it is joined.
  void preview_room(std::string room, std::vector<std::string> via);
  // A person's profile -- their name and picture -- from their server:
  // profile_found, for one met outside the rooms, a forward's sender.
  void fetch_profile(std::string user);
  void set_profile(user_profile profile);
  void upload_profile_banner(std::string bytes, std::string name, std::string mime);
  void remove_profile_banner();
  std::expected<std::string, failure> upload_content(const std::string& bytes, std::string_view name, std::string_view mime);
  void fetch_presence(std::string user);
  void set_presence(presence now);
  // Its sessions (devices), as Element's Sessions: listed; one renamed;
  // some signed out -- the server asking for the password, it is given
  // (the one typed, else the one logged in with).
  void list_sessions();
  // How a 401's interactive auth is answered: with the password, where a
  // flow of it is the password alone and there is one; else on a page in
  // the browser -- an OIDC server's page for a cross-signing reset where it
  // names one (MSC4312), else the spec's fallback page for the first stage
  // of the first flow not done; else not at all.
  struct uia_password {
    std::string given;
  };
  struct uia_browser {
    std::string url;
  };
  struct uia_none {};
  using uia_way_t = spl::variant<uia_password, uia_browser, uia_none>;
  uia_way_t uia_answer(const loom::error& said, const std::string& given);
  // What was asked while its auth is done in the browser: done again with
  // the session once Continue is pressed -- the same request, as the
  // server's session is for it.
  struct uia_sign_out {
    std::vector<std::string> devices;
  };
  // Asked by what the whole account is (encryption's cross-signing): it
  // goes on with it itself (continue_uia), holding what it was for.
  struct uia_whole {};
  struct pending_uia {
    std::string session;
    spl::variant<uia_sign_out, uia_whole> what;
  };
  std::optional<pending_uia> uia_;
  void rename_session(std::string device, std::string name);
  void sign_out_sessions(std::vector<std::string> devices, std::string password);
  // A step of interactive auth done in the browser: what it was for, done
  // again with its session; or let go.
  void continue_uia();
  void cancel_uia() { uia_.reset(); }
  // A sticker sent: an m.sticker, its picture's URL and its name -- an
  // answer to a message, where one is being answered.
  void send_sticker(std::string room, mux::emote sticker, std::optional<std::string> reply_to = std::nullopt);
  void load_newer(std::string room, std::string from);

  // An avatar's picture: the server's thumbnail of an mxc:// URI, at the size
  // it is drawn at twice over, handed on for `key`. The authenticated media
  // API first (v1.11), the older one where the server has no such thing.
  void fetch_avatar(std::string source, std::string of);
  // What an mxc:// URI keeps: its thumbnail at `size` (cropped to a square,
  // or scaled to fit), or, where `size` is 0, the whole of it -- handed on
  // for `key`. The authenticated media API first, the older one where the
  // server has no such thing.
  void fetch_media(std::string source, media_use_t use, int size, bool crop = false);
  // A download of the whole of `source` stopped, where it is going on.
  void cancel_media(std::string source) { cancelled_.insert(std::move(source)); }
  // Downloads to stop, as their progress is next said. On the loop's thread.
  std::set<std::string> cancelled_;

  // A file sent: shown at once under `local` (its picture, where it is one,
  // already known to the window), uploaded to the media repository, and
  // sent as m.image or m.file -- its caption the body, its name apart
  // (Matrix 1.10) -- then known by the event the server gives it.
  void send_file(std::string room, std::string local, std::string bytes, std::string name, std::string mimetype,
                 bool image, int width, int height, std::string caption,
                 std::optional<std::string> reply_to = std::nullopt, plugin_message_parts parts = {},
                 std::optional<video_look> video = std::nullopt);

  // A message of one's own edited (m.replace): the new text in its place.
  void edit(std::string room, std::string event, std::string text, std::vector<styled_run> styles = {}, std::vector<mention> mentions = {});
  // A message removed (redacted).
  void remove(std::string room, std::string event);

  // A reaction to a message put, or taken back: m.reaction with its key,
  // or the redaction of the account's own.
  void react(std::string room, std::string target, std::string key, bool on,
             std::optional<std::string> shortcode = std::nullopt);

  // The account leaves a room; the next sync says it has, and the room goes.
  void leave(std::string room);

  // A text message sent to a room, from a fiber of its own. It is in the
  // conversation at once, under its transaction id; the server's answer
  // gives it its event id, and the echo in the next sync is the same message.
  // Under `local` where the window gave it one -- the message already in
  // its chat under it -- else one made here.
  void send(std::string room, std::string body, std::optional<std::string> reply_to = std::nullopt,
            std::vector<mention> mentions = {}, std::vector<styled_run> styles = {},
            std::optional<std::string> local = std::nullopt, plugin_message_parts parts = {});
  // A message as a slash command made it: its body and HTML as they are --
  // no Markdown read into it -- as a text or an emote (/me), answering one
  // where it does.
  void send_as(std::string room, std::string body, std::optional<std::string> html, bool emote,
               std::optional<std::string> reply_to = std::nullopt);
  // The account's name and nothing else of its profile (/nick): set_profile
  // writes all of it -- pronouns, biography, banner -- from what it is given.
  void set_display_name(std::string name);

  // What a plugin's Matrix side (mux.plugins.matrix) does through the
  // account: an event of its own sent to a room -- encrypted where the room
  // is, as a message is; a request made of the server, its answer given to
  // `then` on the account's fiber; a change told to the program; and this
  // session's party, as a call names it: its device.
  template <class Content>
  void send_event(std::string room, std::string type, Content content) {
    // These events form a protocol sequence (invite/answer, candidates,
    // hangup). Separate sending fibers can overtake each other while HTTP
    // or encryption yields, even when the caller enqueues them in order.
    plugin_events_.push_back(loom::cs::send_message{
        .room_id = std::move(room), .event_type = std::move(type),
        .txn_id = this->transaction(), .body = as_body(content)});
    if (sending_plugin_events_)
      return;
    sending_plugin_events_ = true;
    this->spawn_sending([this] {
      try {
        while (!plugin_events_.empty()) {
          auto event = std::move(plugin_events_.front());
          plugin_events_.pop_front();
          if (!api_)
            continue;
          const auto type = event.event_type;
          const auto room = event.room_id;
          auto sent = this->send_room_event(std::move(event));
          if (!sent) {
            log(id_, "could not send {} in {}", type, room);
            // Later signals cannot repair a missing invite or answer.
            plugin_events_.clear();
          }
        }
      } catch (...) {
        plugin_events_.clear();
        sending_plugin_events_ = false;
        throw;
      }
      sending_plugin_events_ = false;
    });
  }

  template <class Request, class Then>
  void ask_server(Request request, Then then) {
    this->spawn_guarded([this, request = std::move(request), then = std::move(then)] mutable {
      if (!api_)
        return;
      then(perform(*api_, request));
    });
  }
  // An event a plugin fetched (a thread's root, listed): taken as one come
  // aside, out of the timeline -- decrypted, made a message, its plugins
  // asked what it is to them.
  void took_aside(const conversation_id& in, const loom::ev::timeline_event& one) { this->event(in, one, placement::aside{}); }
  template <class Change>
  void tell_program(Change change) {
    sink_(std::move(change));
  }
  [[nodiscard]] std::string party() const { return how_.device_id.value_or("mux"); }
  // Work of a plugin's on the account's own fiber, where what follows may be
  // read and done: requests waited for in turn, as the account's own are.
  template <class Work>
  void on_fiber(Work work) {
    this->spawn_guarded(std::move(work));
  }
  // The account as synced -- its account data, the rooms joined and their
  // state -- read on its fiber: what a plugin's requests are made from.
  [[nodiscard]] const loom::client::state& synced() const { return state_; }
  // A request made of the server on the account's fiber, its answer as
  // the account's own are read.
  template <class Endpoint>
  auto request(const Endpoint& endpoint) {
    return this->perform(*api_, endpoint);
  }
  [[nodiscard]] bool connected() const { return static_cast<bool>(api_); }
  // An event of any type sent to a room, its content as typed (a JSON
  // object) -- encrypted where the room is, a relation it says kept out of
  // the ciphertext: what a plugin's developer tools send.
  auto send_written(std::string room, std::string type, const std::string& json) {
    const auto typed = knot::try_read<relation_said>(json);
    return this->send_room_event(loom::cs::send_message{.room_id = std::move(room), .event_type = std::move(type),
                                                        .txn_id = this->transaction(), .body = knot::raw{json}},
                                 typed ? typed->relates_to : std::nullopt);
  }
  // A file put on the server: its mxc:// URL, or why not.
  auto upload(const std::string& bytes, std::string_view name, std::string_view mime) {
    return this->upload_content(bytes, name, mime);
  }
  // Account data a plugin set, kept as the server now has it, and every
  // chat made again from it -- its emoji, where a pack was taken on.
  void account_data_set(std::string type, loom::ev::account_data_event event) {
    snapshot_dirty_ = true;
    state_.account_data.insert_or_assign(std::move(type), std::move(event));
    for (const auto& room : state_.joined)
      conversation(conversation_id{id_, room.first}, room.second);
  }


  // The account as made (account_of): this one, or a plugin's over it.
  [[nodiscard]] account_of<Sink>& whole() { return static_cast<account_of<Sink>&>(*this); }

  // ---- End-to-end encryption, where a plugin makes it -------------------------
  // (contract::matrix_account: src/plugins/encryption.) The plugin's account
  // hides each of these with its own, and the account calls them through
  // whole(). Without it, nothing is encrypted, nor read encrypted, and an
  // encrypted room is never sent to in the clear.
  void start_crypto() {}
  void device_extensions(loom::cs::sliding_sync::body_t::extensions_t&) {}
  void crypto_answer(const loom::cs::sliding_sync::response_t&) {}
  [[nodiscard]] bool encrypting() const { return false; }
  // The E2EE store's word on a room being encrypted, and a room put in it:
  // kept there too, beside the account's own file.
  [[nodiscard]] bool store_says_encrypted(std::string_view) { return false; }
  void store_encrypted(std::string_view) {}
  [[nodiscard]] proto::matrix::security_state security_now() { return proto::matrix::security_state{id_, false, false}; }
  void mentions_from(const conversation_id&, const loom::ev::net_mux_mentions_read_content_t&) {}
  [[nodiscard]] bool verification_in_room(const conversation_id&, const loom::ev::timeline_event&, placement_t) { return false; }
  void verification_request_in_room(const conversation_id&, const loom::ev::timeline_event&, const loom::ev::m_room_message_content_t&) {}
  // Interactive auth done in the browser for what the whole account asked
  // (uia_whole): gone on with, by it. Nothing here.
  void continue_uia(const std::string&) {}
  // Encrypted media, where encryption is (the plugin's): whether a file is
  // sealed, and opened; a file sealed before its upload -- its ciphertext,
  // and a number for what opens it -- and, once uploaded, said as the event
  // names it (an EncryptedFile, or a message's file part); an event's file
  // heard: its URI, what opens it kept. Here, none: nothing is sealed.
  [[nodiscard]] bool media_sealed(std::string_view) const { return false; }
  [[nodiscard]] std::optional<std::string> media_opened(std::string_view, const std::string&) const { return std::nullopt; }
  [[nodiscard]] std::optional<sealed_media> seal_media(std::string_view) { return std::nullopt; }
  [[nodiscard]] knot::raw sealed_media_file(std::uint64_t, const std::string&) { return knot::raw{"{}"}; }
  [[nodiscard]] knot::raw sealed_media_part(std::uint64_t, const std::string&) { return knot::raw{"{}"}; }
  [[nodiscard]] std::optional<std::string> media_heard(const message_file_t&) { return std::nullopt; }
  template <class Ask>
  std::expected<typename Ask::response, failure> send_encrypted(Ask ask, std::optional<knot::raw>) {
    throw plaintext_refused(conversation_id{id_, ask.room_id}, ask.txn_id,
                            std::string("Not sent: this room is end-to-end encrypted, and ") + kWithoutEncryption);
  }
  static constexpr std::string_view kWithoutEncryption = "this mux is built without end-to-end encryption.";
  void without_encryption() { sink_(change::refused{id_, "Not done: " + std::string(kWithoutEncryption)}); }
  void tell_trust(std::string) {}
  void tell_devices(std::string) {}
  void set_mentions_sharing(bool shared, bool sealed) {
    how_.mentions_shared = shared;
    how_.mentions_sealed = sealed;
  }
  void share_marks_seen(std::string, std::vector<std::string>) {}
  void accept_identity(std::string) {}
  void verify_start(std::string, std::optional<std::string>) { this->without_encryption(); }
  void verify_accept(std::string) {}
  void verify_confirm(std::string, bool) {}
  void verify_cancel(std::string) {}
  void setup_cross_signing(std::string, bool = false) { this->without_encryption(); }
  void restore_cross_signing(std::string) { this->without_encryption(); }
  void reset_backup() { this->without_encryption(); }
  void delete_backup() { this->without_encryption(); }
  void sign_out_unverified(std::string) { this->without_encryption(); }
  void export_room_keys(std::string, std::string) { this->without_encryption(); }
  void import_room_keys(std::string, std::string) { this->without_encryption(); }
 protected:
  void say(connection_t state);

  // A state event of a room set, its content given; and what was asked of a
  // room, logged where it failed.
  void set_room_state(const std::string& room, std::string type, const auto& content, std::string key = {});
  [[nodiscard]] std::string server_of(const std::string& room) const;
  void send_text(const conversation_id& in, const std::string& room, const std::string& txn, knot::raw body,
                 std::optional<knot::raw> relates_to);
  void told_failing(const std::string& room, const char* what, const auto& done) {
    if (!done)
      log(id_, "could not {} in {}: {}", what, room, done.error().said());
  }
  // A request made and its answer read into its type.
  template <class Endpoint>
  // `way`: the pool's lane it goes in -- what fills in behind (a gap caught
  // up on) never takes the connection a message sent waits for.
  std::expected<typename Endpoint::response, failure> perform(auto& over, const Endpoint& endpoint,
                                                              std::chrono::seconds timeout = std::chrono::seconds(60),
                                                              http::lane way = http::lane::user) {
    const loom::request asked = endpoint.to_send();
    try {
      const std::optional<std::string_view> bearer =
          asked.authenticated && token_ ? std::optional<std::string_view>(*token_) : std::nullopt;
      // The exchange is one function of mux.http's, not the request
      // templates inlined into every endpoint's perform; it puts the
      // request in its lane where it goes through a pool.
      const auto got = [&] {
        return http::exchange(over, asked.method_name(), asked.target, asked.body, bearer, timeout, asked.content_type, way);
      }();
      auto read = loom::read<Endpoint>(got.status, got.body);
      if (!read) {
        loom::error said = std::move(read).error();
        if (!said.retry_after_ms)
          said.retry_after_ms = got.retry_after_ms;
        return std::unexpected(failure{std::move(said), {}});
      }
      return std::move(*read);
    } catch (const net::failure& failed) {
      return std::unexpected(failure{std::nullopt, failed.what()});
    }
  }

  // The client-server API's base URL: the one given, or the one the server
  // name's .well-known says (the spec's server discovery), or the server
  // name itself.
  std::optional<http::url> homeserver();

  void run();

  // Rooms known to be encrypted: never sent to in the clear, whatever their
  // state says later -- a server that drops or hides m.room.encryption does
  // not turn a room back to plain text (the spec's "no downgrade"). Kept in
  // a file of their own beside the sync, apart from the E2EE store: one that
  // does not start does not make them forgotten (review 4, M1).
  std::set<std::string, std::less<>> encrypted_rooms_;
  [[nodiscard]] bool encrypted_room(std::string_view room);
  void remember_encrypted(std::string_view room);
  // When each room was encrypted, at the latest: the earliest time ever
  // seen for it -- its m.room.encryption's, or an encrypted event's -- kept
  // beside the rooms. A server that sends that state again later, or with
  // a later time, does not move it: messages put in the clear before it
  // would no longer say "not encrypted" (review 6).
  std::map<std::string, std::int64_t, std::less<>> encrypted_since_;
  using since_t = std::chrono::sys_time<std::chrono::milliseconds>;
  [[nodiscard]] std::optional<since_t> encrypted_by(std::string_view room, std::optional<since_t> seen);
  void save_encrypted();
  // A message, added: one that came in the clear, live, into a room known
  // to be encrypted, says so whatever its time says (review 6).
  void added(message made, placement_t where, bool sealed) {
    const bool live = spl::visit(spl::overloaded{[](placement::at_end) { return true; }, [](const auto&) { return false; }}, where);
    made.came_plain = !sealed && live && encrypted_rooms_.contains(made.in.id);
    sink_(change::message_added{std::move(made), where});
  }
  [[nodiscard]] std::filesystem::path encrypted_rooms_file() const;
  void load_encrypted();
  // What was to go in the clear into an encrypted room (#12169, review 4,
  // H2): thrown where it would leave, before any of it does -- the text, the
  // file's bytes -- and caught where its fiber began: the message marked not
  // sent, the user told in a dialog. This client does not send encrypted
  // yet (part 2 of the E2EE PR).
  using plaintext_refused = client::plaintext_refused;
  void refuse_plaintext(std::string_view room, std::string_view local) {
    if (!this->encrypted_room(room))
      return;
    log(id_, "not sent: {} is encrypted, and files are not sent encrypted yet", room);
    throw plaintext_refused(conversation_id{id_, std::string(room)}, std::string(local));
  }
  // A room event sent: encrypted where the room is -- or, where it cannot
  // be, not sent at all.
  template <class Ask>
  auto send_room_event(Ask ask, std::optional<knot::raw> relates_to = std::nullopt) {
    if (this->encrypted_room(ask.room_id))
      return this->whole().send_encrypted(std::move(ask), std::move(relates_to));
    return perform(*api_, ask);
  }
  std::deque<loom::cs::send_message> plugin_events_;
  bool sending_plugin_events_ = false;
  // A fiber of this account. What it throws past its own handling -- the
  // unforeseen, a bug -- is caught here: let out, it left the loop and
  // stopped every account's network without a word. It is logged
  // and said; the account shows as failed, to be connected again from what
  // it kept, so that nothing half done of it is relied on.
  template <class Body>
  void spawn_guarded(Body body) {
    loop_->spawn([this, body = std::move(body)] mutable {
      try {
        body();
      } catch (const std::exception& failed) {
        log(id_, "stopped by an error: {}", failed.what());
        this->say(connection::failed{std::format("Stopped by an error: {}", failed.what())});
      }
    });
  }
  // A fiber that sends: a refusal of it caught here, for every sender alike.
  template <class Body>
  void spawn_sending(Body body) {
    this->spawn_guarded([this, body = std::move(body)] mutable {
      try {
        body();
      } catch (const plaintext_refused& refused) {
        sink_(change::delivery_changed{refused.in, refused.local, delivery::failed{}});
        sink_(change::refused{id_, refused.what()});
      }
    });
  }

  // The file the sync is kept in, for this account.
  std::filesystem::path kept_file() const;
  // The sync as it stands, as a sync's answer: every joined room's state,
  // its timeline since its last gap and where that pages back from, its
  // summary, unread counts and data; the account's data; and the token to
  // go on from. Read back, it is applied as an answer is.
  bool save_kept() const;
  void load_kept();

  // What the rooms a sync named look like now, and what their timelines
  // brought.
  void tell(const loom::cs::sync::response& got);
  void tell_presence(const loom::cs::sync::response& got);

  // A room's picture: its own, or, for a chat with one other person, theirs.
  std::optional<std::string> avatar_of(const std::string& room, const loom::client::joined_room& kept) const;


  bool direct(const std::string& room) const;

  void conversation(const conversation_id& in, const loom::client::joined_room& kept);

  // A state event's content, as a tree; null where the room has none.
  // The custom emoji usable in a room: the user's own (im.ponies.user_emotes)
  // and the room's packs (im.ponies.room_emotes), a shortcode once.
  [[nodiscard]] mux::emote_list emotes_of(const loom::client::joined_room& kept, bool stickers = false) const;
  [[nodiscard]] mux::emote_list emotes_in(const std::string& room) const;

  // Who is in a room, as its state says: those joined, by their names there.
  // Who is in a room: all of it, where it was asked for (/joined_members),
  // with what the syncs say over it -- a sync's state has only those who
  // spoke lately, the members being loaded lazily -- those who left or were
  // banned taken out.
  void members(const conversation_id& in, const loom::client::joined_room& kept);
 public:
  // A room joined, by its id or an alias, through the servers `via` names:
  // it comes with the next sync.
  void join(std::string room, std::vector<std::string> via);
  void knock(std::string room, std::vector<std::string> via, std::string reason);
  // A room's members, all of them, from the server: kept, and said.
  void fetch_members(std::string room);
  std::map<std::string, std::map<std::string, mux::member>> full_members_;

 protected:

  // An event of a room's timeline, as changes: at the end, or before the
  // rest where it is history paged back to.
  // `sealed`: it came end-to-end encrypted, and was read here -- an edit
  // so is one an encrypted message may take (review 4, H3).
  // What a sync tells is history, not news, while this is set: the first
  // sync of a login, and the sync kept on disk told again at a start. Its
  // events are shown, but mark no mention or reaction as unseen and ring
  // no call -- a login showed every old mention as new.
  std::optional<loom::cs::sync::set_presence_t> chosen_presence_;
  bool telling_history_ = false;
  // The sync kept on disk told again at a start: its ephemeral events --
  // who was typing, receipts -- long past, and not given to the plugins.
  bool telling_kept_ = false;
  // Events told now are news, though they go into the window -- to a
  // plugin that hears them (a call's signals):
  // a live sync's gap caught up (the sliding sync brings only a room's
  // newest event, and Element sends an invite and its candidates, an answer
  // and its candidates, back to back), or news decrypted once its key came.
  bool late_news_ = false;
  struct late_news_while {
    bool& live;
    bool was;
    explicit late_news_while(bool& flag, bool now) : live(flag), was(flag) { live = was || now; }
    ~late_news_while() { live = was; }
  };
  // Whether an event placed so is news: come at the end, not from history.
  // (Whether an event so placed is news is placed_as_news(), a plain
  // function, with telling_history_: an inline member of this template
  // called where the account is explicitly instantiated was not emitted
  // anywhere, and the link failed on it.)
  void event(const conversation_id& in, const loom::ev::timeline_event& one, placement_t where = placement::at_end{},
             bool sealed = false);
  // Who sent each event seen lately, by its id: who a reply answers is
  // mentioned in it (m.mentions), as the spec asks of a reply. Held to a
  // number; one not held asked of the server.
  std::map<std::string, std::string> senders_;
  static constexpr std::size_t kSendersHeld = 20000;
  void remember_sender(const std::string& event, const std::string& sender) {
    if (senders_.size() >= kSendersHeld)
      senders_.clear();
    senders_.insert_or_assign(event, sender);
  }
  [[nodiscard]] std::optional<std::string> sender_of(const std::string& room, const std::string& event) {
    if (const auto found = senders_.find(event); found != senders_.end())
      return found->second;
    if (!api_)
      return std::nullopt;
    auto got = perform(*api_, loom::cs::get_one_room_event{.room_id = room, .event_id = event});
    if (!got)
      return std::nullopt;
    this->remember_sender(event, got->sender);
    return got->sender;
  }
  // Who a message mentions, with who it answers among them (not oneself):
  // the spec's rule for a reply (Matrix 1.7, m.mentions).
  [[nodiscard]] std::vector<std::string> mentioned_with_reply(const std::string& room, std::vector<std::string> users,
                                                              const std::optional<std::string>& reply_to) {
    if (reply_to)
      if (const auto who = this->sender_of(room, *reply_to); who && *who != id_.address && !std::ranges::contains(users, *who))
        users.push_back(*who);
    return users;
  }

  // An encrypted message: said to be there, not yet readable.
  void encrypted(const conversation_id& in, const loom::ev::timeline_event& one,
                 std::chrono::sys_time<std::chrono::milliseconds> at, placement_t where);
  // A redaction: a reaction taken back, or a message removed.
  void redaction(const conversation_id& in, const loom::ev::timeline_event& one,
                 std::chrono::sys_time<std::chrono::milliseconds> at, placement_t where);
  // What is done in a room rather than said, as a line of its own; and a
  // person's name there, as the room's state has it.
  void service(const conversation_id& in, const loom::ev::timeline_event& one,
               std::chrono::sys_time<std::chrono::milliseconds> at, placement_t where, std::string said,
               room_event_t kind = room_event::other{}, std::optional<std::string> html = std::nullopt);
  void done(const conversation_id& in, const loom::ev::timeline_event& one, event_type_t type,
            std::chrono::sys_time<std::chrono::milliseconds> at, placement_t where);
  // An event a plugin hears, as it is told it: where it is, when, and
  // whether it is news -- come at the end, or caught up or decrypted late
  // (late_news_) -- or the history a first sync tells.
  struct heard_here {
    account* self;
    const conversation_id& in;
    const loom::ev::timeline_event& event;
    std::chrono::sys_time<std::chrono::milliseconds> at;
    placement_t where;
    std::optional<std::string> text;
    [[nodiscard]] bool news() const { return placed_as_news(where) || self->late_news_; }
    [[nodiscard]] bool history() const { return self->telling_history_; }
    [[nodiscard]] bool mine() const { return event.sender == self->id_.address; }
    [[nodiscard]] std::string party() const { return self->party(); }
    template <class Change>
    void tell(Change change) const {
      self->sink_(std::move(change));
    }
  };
  using sink_plugins_tag = type_tag<typename heard_plugins<Sink>::type>;
  template <class Content, template <class...> class List, class... Plugins>
  static constexpr bool heard_by(type_tag<List<Plugins...>>) {
    return (hears<Plugins, Content, heard_here> || ...);
  }
  // Whether any plugin hears a content of this type.
  template <class Content>
  static constexpr bool plugins_hear() {
    return heard_by<Content>(sink_plugins_tag{});
  }
  template <class Plugin, class Content>
    requires hears<Plugin, Content, heard_here>
  static bool told(const Content& content, heard_here& what) {
    return spl::visit(spl::overloaded{[&](heard::line line) {
                        if (!line.text.empty()) what.text = std::move(line.text);
                        return true;
                      }, [](heard::quiet) { return false; }},
                      heard_t{matrix_heard(contract::matrix_events{}, type_tag<Plugin>{}, content, what)});
  }
  template <class Plugin, class Content>
  static bool told(const Content&, heard_here&) {
    return false;
  }
  // A message made of an event, given to every plugin that makes something
  // of it (makes_messages).
  template <class Plugin>
    requires makes_messages<Plugin>
  static void made_for(const loom::ev::timeline_event& one, const std::optional<relates_t>& relates, bool sealed_room, message& made) {
    matrix_message_made(contract::matrix_events{}, type_tag<Plugin>{}, one, relates, sealed_room, made);
  }
  template <class Plugin>
  static void made_for(const loom::ev::timeline_event&, const std::optional<relates_t>&, bool, message&) {}
  // What a message sent says, as each plugin's part of it has it said
  // (matrix_said: a thread's root and latest, for an answer in one).
  template <class Plugin, class Said>
    requires requires(const plugin_message_parts& parts, Said& said) { matrix_said(contract::matrix_events{}, type_tag<Plugin>{}, parts, said); }
  static void said_for(const plugin_message_parts& parts, Said& said) {
    matrix_said(contract::matrix_events{}, type_tag<Plugin>{}, parts, said);
  }
  template <class Plugin, class Said>
  static void said_for(const plugin_message_parts&, Said&) {}
  template <template <class...> class List, class... Plugins, class Said>
  static void plugins_say(type_tag<List<Plugins...>>, const plugin_message_parts& parts, Said& said) {
    (said_for<Plugins>(parts, said), ...);
  }
  template <template <class...> class List, class... Plugins>
  static void plugins_make(type_tag<List<Plugins...>>, const loom::ev::timeline_event& one, const std::optional<relates_t>& relates,
                           bool sealed_room, message& made) {
    (made_for<Plugins>(one, relates, sealed_room, made), ...);
  }
  // A room's ephemeral events, given to every plugin that hears them
  // (hears_ephemeral).
  template <class Plugin, class Events>
    requires hears_ephemeral<Plugin, Events, account>
  void ephemeral_for(const conversation_id& in, const Events& events) {
    matrix_ephemeral(contract::matrix_events{}, type_tag<Plugin>{}, in, events, *this);
  }
  template <class Plugin, class Events>
  void ephemeral_for(const conversation_id&, const Events&) {}
  template <class Plugin, class Room>
    requires hears_rooms<Plugin, Room, account>
  void room_for(const conversation_id& in, const Room& kept) {
    matrix_room(contract::matrix_events{}, type_tag<Plugin>{}, in, kept, *this);
  }
  template <class Plugin, class Room>
  void room_for(const conversation_id&, const Room&) {}
  template <template <class...> class List, class... Plugins, class Room>
  void plugins_hear_room(type_tag<List<Plugins...>>, const conversation_id& in, const Room& kept) {
    (this->template room_for<Plugins>(in, kept), ...);
  }
  template <template <class...> class List, class... Plugins, class Events>
  void plugins_hear_ephemeral(type_tag<List<Plugins...>>, const conversation_id& in, const Events& events) {
    (this->template ephemeral_for<Plugins>(in, events), ...);
  }
  // Told to every plugin that hears it: a line in the timeline where any
  // says so.
  template <class Content, template <class...> class List, class... Plugins>
  bool tell_plugins(type_tag<List<Plugins...>>, const Content& content, heard_here& what) {
    return (std::size_t{0} + ... + (told<Plugins>(content, what) ? std::size_t{1} : std::size_t{0})) > 0;
  }
  [[nodiscard]] std::string name_in(const std::string& room, const std::string& user) const;

  // A message's body: its plain text, and its HTML where it says it has
  // org.matrix.custom.html.
  static body body_of(std::string plain, const std::optional<std::string>& format,
                      const std::optional<std::string>& formatted_body);

  struct reaction {
    std::string target, key, who;
  };

  // The sync's long poll, to be cut short -- the machine woken from sleep, a
  // push come: whether the sync is still there, and whether it was cut.
  struct waking {
    bool alive = true;
    bool woke = false;
  };
  std::shared_ptr<waking> waking_;
  http::connection* long_poll_ = nullptr;
  void cut_long_poll();
  // UnifiedPush's endpoint, and the one the server was given.
  std::optional<std::string> push_endpoint_;
  std::optional<std::string> pushed_to_;
  void register_pusher();

  net::loop* loop_;
  net::tls* tls_;
  settings how_;
  Sink sink_;
  account_id id_;
  std::string localpart_, server_name_;
  std::optional<std::string> token_;
  // The rooms whose place to page back from was told.
  std::set<std::string> paged_;
  std::set<std::string> announced_;
  // Borrowed by request fibers, including while the sync fiber unwinds.
  // Accounts outlive their tasks; a stopped pool rejects further requests.
  std::unique_ptr<http::pool> api_;
  loom::client::state state_;
  // A source includes its event type: two formats may use the same state key.
  using pack_source = std::tuple<std::optional<std::string>, std::string, std::string>;
  using pack_sources = std::vector<pack_source>;
  mutable std::map<std::pair<bool, pack_sources>, mux::emote_list> emote_lists_;
  bool snapshot_dirty_ = false;
  // Simplified sliding sync (MSC4186), where the server has it: whether it
  // is used, where its last answer left off, and how many rooms its list
  // holds.
  bool sliding_ = false;
  std::optional<std::string> sliding_pos_;
  std::int64_t sliding_range_ = 200;
  // The room being read: followed apart, with more of its newest -- set from
  // the program's thread through the loop, read by the sync.
  std::optional<std::string> followed_room_;
  std::map<std::string, reaction> reactions_;
  // A transaction id, unique across runs and not only within one. A server
  // remembers the ids it has seen per access token and answers a repeated
  // one with the event it made the first time, sending nothing: a counter
  // from zero at every start sent "mux1" again after a restart, the answer
  // was the old message's event, and the message written -- shown for a
  // moment as it went -- merged into that old one and was never sent.
  // The direct rooms, as m.direct said at the sync they were read at.
  mutable std::set<std::string, std::less<>> direct_rooms_;
  mutable std::optional<std::optional<std::string>> direct_rooms_since_;
  [[nodiscard]] std::string transaction() { return std::format("mux-{}-{}", run_, ++transactions_); }
  std::uint64_t transactions_ = 0;
  // When this run began, in the clock's ticks: what makes its ids its own.
  std::int64_t run_ = std::chrono::system_clock::now().time_since_epoch().count();
  bool stopping_ = false;
};

}  // namespace mux::proto::matrix::client
