// SPDX-License-Identifier: AGPL-3.0-only
// mux.plugin.encryption.matrix:keys -- What comes for this device: room keys vetted, keys exported and imported, secrets, trust and sessions, read mentions shared.
export module mux.plugin.encryption.matrix:keys;

import mux.vault;
import std;
import loom.crypto;
import splice;
import knot;
import loom.cs.sliding_sync;
import loom.cs.versions;
import loom.api;
import loom.ev;
import loom.state;
import loom.cs.joining;
import loom.cs.leaving;
import loom.cs.login;
import loom.cs.message_pagination;
import loom.cs.receipts;
import loom.cs.redaction;
import loom.cs.room_send;
import loom.cs.rooms;
import loom.cs.sync;
import loom.cs.typing;
import loom.cs.wellknown;
import mux.config;
import mux.core;
import mux.http;
import mux.net;
import splice.bytes;
import loom.cs.account_data;
import loom.media;
import chevron.escape;
import mux.logic.forwarding;
import loom.cs.key_backup;
import loom.cs.keys;
import loom.cs.event_context;
import loom.cs.users;
import loom.cs.relations;
import loom.cs.room_summary;
import loom.cs.list_public_rooms;
import loom.cs.space_hierarchy;
import loom.cs.cross_signing;
import loom.cs.room_state;
import loom.cs.content_repo;
import loom.cs.authed_content_repo;
import loom.cs.create_room;
import loom.cs.kicking;
import loom.cs.banning;
import loom.cs.inviting;
import loom.cs.profile;
import loom.cs.presence;
import loom.cs.device_management;
import loom.cs.pusher;
import mux.logic.formatting;
import loom.names;
import mux.logic.reactions;
import loom.cs.to_device;
import loom.cs.room_upgrades;
import loom.cs.knocking;
import mux.composition;
import mux.proto.matrix.requests;
import mux.proto.matrix.client;
import mux.plugin.encryption.types;
import mux.plugin.encryption.changes;
import :account;

// The members defined here are declared in :account.
namespace mux::proto::matrix::client {

// Read mentions shared between this account's sessions: a room's account
// data, net.mux.mentions_read (loom's net_mux_mentions_read_content_t) --
// seen, the event IDs, in the clear; or sealed, as Secret Storage seals a
// secret, under a key of its own named for the room.
using mentions_read = loom::ev::net_mux_mentions_read_content_t;
inline constexpr std::string_view kMentionsRead = "net.mux.mentions_read";
inline constexpr std::string_view kMentionsKeySecret = "net.mux.mentions_key";
// The most a room's list keeps: what each session keeps, a few times over.
inline constexpr std::size_t kMentionsShared = 2000;
[[nodiscard]] inline std::string mentions_sealed_for(std::string_view room) {
  return std::string(kMentionsRead) + ":" + std::string(room);
}

// What of the sessions the user has been told, kept beside the account: the
// sessions of this device told they are not verified, and the other
// sessions told as new logins. Each said once, not at every start -- the
// notice came up again each time the app was opened, however often it had
// been read.
struct sessions_told {
  std::vector<std::string> unverified_here;
  std::vector<std::string> others;
  friend consteval auto json_schema(knot::type<sessions_told>) { return knot::schema<sessions_told>(); }
};

// What a sliding sync's answer brought for this device: to-device messages
// -- Olm, carrying room keys -- and how many one-time keys the server holds.
template <class Sink>
void encrypted_account<Sink>::crypto_answer(const loom::cs::sliding_sync::response_t& got) {
  if (!crypto_ || !got.extensions)
    return;
  try {
    this->crypto_answer_now(got);
  } catch (const std::exception& failed) {
    log(id_, "what came for this device was not all read: {}", failed.what());
  }
  this->tell_store_behind();
}

template <class Sink>
void encrypted_account<Sink>::crypto_answer_now(const loom::cs::sliding_sync::response_t& got) {
  // What the last answer's messages left unsaved, saved first.
  crypto_->flush();
  for (const unvetted_key& one : std::exchange(unvetted_, {}))
    this->vet_room_key(one.offer, one.tries);
  // Messages not shown for want of knowing whose key they came with, read
  // again: the server answers now.
  if (const auto now = std::chrono::steady_clock::now(); !unowned_.empty() && (!unowned_read_at_ || now - *unowned_read_at_ > std::chrono::minutes(1))) {
    unowned_read_at_ = now;
    for (const std::string& session : std::exchange(unowned_, {}))
      this->decrypt_waiting(session);
  }
  const auto& extensions = *got.extensions;
  if (extensions.to_device) {
    if (extensions.to_device->events)
      for (const auto& one : *extensions.to_device->events) try {
        spl::visit(spl::overloaded{[&](const loom::ev::m_room_encrypted_content_t& content) {
                                           if (auto said = crypto_->to_device(one.sender.value_or(""), content))
                                             spl::visit(spl::overloaded{[&](const crypto::room_key_offer& offer) { this->vet_room_key(offer); },
                                                                              [&](const crypto::secret_got& got) { this->secret_in(got); },
                                                                              [&](const crypto::forwarded_key_got& got) { this->forwarded_in(got); }},
                                                           *said);
                                         },
                                         [&](const loom::ev::m_room_key_withheld_content_t& content) { this->withheld_in(content); },
                                         [&](const loom::ev::m_secret_request_content_t& content) {
                                           this->secret_request_in(one.sender.value_or(""), content);
                                         },
                                         [&](const loom::ev::m_key_verification_request_content_t& content) {
                                           this->verification_in(one.sender.value_or(""), content);
                                         },
                                         [&](const loom::ev::m_key_verification_ready_content_t& content) {
                                           this->verification_in(one.sender.value_or(""), content);
                                         },
                                         [&](const loom::ev::m_key_verification_start_content_t& content) {
                                           this->verification_in(one.sender.value_or(""), content);
                                         },
                                         [&](const loom::ev::m_key_verification_accept_content_t& content) {
                                           this->verification_in(one.sender.value_or(""), content);
                                         },
                                         [&](const loom::ev::m_key_verification_key_content_t& content) {
                                           this->verification_in(one.sender.value_or(""), content);
                                         },
                                         [&](const loom::ev::m_key_verification_mac_content_t& content) {
                                           this->verification_in(one.sender.value_or(""), content);
                                         },
                                         [&](const loom::ev::m_key_verification_cancel_content_t& content) {
                                           this->verification_in(one.sender.value_or(""), content);
                                         },
                                         [](const auto&) {}},
                      one.content.data());
      } catch (const std::exception& failed) {
        // That one alone: the rest of what came with it is read.
        log(id_, "a message for this device from {} not read: {}", one.sender.value_or("?"), failed.what());
      }
    for (const auto& [user, curve] : crypto_->take_wedged())
      this->mend_session(user, curve);
    crypto_->went_on_to(extensions.to_device->next_batch);
    // Room keys that came, into the key backup.
    this->upload_backup();
  }
  // No unused fallback key on the server (none, or one used): a new one.
  if (extensions.e2ee && extensions.e2ee->device_unused_fallback_key_types &&
      !std::ranges::contains(*extensions.e2ee->device_unused_fallback_key_types, std::string_view("signed_curve25519")))
    this->upload_fallback_key();
  if (extensions.e2ee && extensions.e2ee->device_one_time_keys_count)
    if (const auto left = extensions.e2ee->device_one_time_keys_count->find("signed_curve25519");
        left != extensions.e2ee->device_one_time_keys_count->end())
      this->upload_keys(left->second);
}

template <class Sink>
void encrypted_account<Sink>::export_room_keys(std::string path, std::string passphrase) {
  this->spawn_guarded([this, path = std::move(path), passphrase = std::move(passphrase)] {
    if (!crypto_) {
      sink_(change::refused{id_, "Not exported: encryption is not running for this account."});
      return;
    }
    const auto sessions = crypto_->export_sessions();
    const std::string text = crypto::export_file(sessions, passphrase);
    std::error_code failed;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), failed);
    { std::ofstream(path, std::ios::binary | std::ios::trunc); }
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace, failed);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out.flush()) {
      sink_(change::refused{id_, std::format("Not exported: {} could not be written.", path)});
      return;
    }
    sink_(change::notice{id_, "Room keys exported",
                         std::format("{} room keys written to {}, sealed under the passphrase.", sessions.size(), path)});
  });
}

template <class Sink>
void encrypted_account<Sink>::import_room_keys(std::string path, std::string passphrase) {
  this->spawn_guarded([this, path = std::move(path), passphrase = std::move(passphrase)] {
    if (!crypto_) {
      sink_(change::refused{id_, "Not imported: encryption is not running for this account."});
      return;
    }
    const std::optional<std::string> read = spl::bytes::file_text(path);
    if (!read) {
      sink_(change::refused{id_, std::format("Not imported: {} could not be read.", path)});
      return;
    }
    const auto sessions = crypto::import_file(*read, passphrase);
    if (!sessions) {
      sink_(change::refused{id_, "Not imported: not a key file, the passphrase is another, or the file was changed."});
      return;
    }
    const std::size_t taken = crypto_->import_sessions(*sessions);
    this->decrypt_all_waiting();
    sink_(change::notice{id_, "Room keys imported",
                         std::format("{} of {} room keys taken (the rest were held already). Messages read with them are "
                                     "marked as from an unverified device: the file is only as good as where it came from.",
                                     taken, sessions->size())});
  });
}

template <class Sink>
std::optional<bool> encrypted_account<Sink>::owns_key(const std::string& user, const std::string& curve25519) {
  const auto key = std::pair(user, curve25519);
  if (const auto known = owns_key_.find(key); known != owns_key_.end())
    return known->second;
  // Not connected (a kept sync read at the start): not known yet, so not
  // shown -- asked once there is a server to ask. Nor where the server has no
  // word of theirs, its own away: not that no device has the key.
  if (!api_)
    return std::nullopt;
  auto got = this->keys_of(user);
  if (!got || !got->device_keys || !got->device_keys->contains(user))
    return std::nullopt;  // asked again later
  const bool owns = crypto::device_of(*got, user, curve25519, crypto_ ? crypto_->pinned_master(user) : std::nullopt).has_value();
  owns_key_.insert_or_assign(key, owns);
  return owns;
}

// The key went to the members joined alone: in a chat just made, the other
// side invited and not in it yet, the first messages were ones they could
// never read -- they came in later, and the key they got began after them.
template <class Sink>
std::optional<std::vector<std::string>> encrypted_account<Sink>::readers_of(const std::string& room) {
  const auto members = perform(*api_, loom::cs::get_joined_members_by_room{.room_id = room});
  if (!members || !members->joined)
    return std::nullopt;
  auto people = *members->joined | std::views::keys | std::ranges::to<std::vector<std::string>>();
  using history = loom::ev::m_room_history_visibility_content_t;
  if (const auto kept = state_.joined.find(room); kept != state_.joined.end())
    if (const auto* rule = kept->second.state.template content<history>("m.room.history_visibility"))
      if (spl::visit(spl::overloaded{[](history::history_visibility_values::joined) { return true; }, [](const auto&) { return false; }},
                     rule->history_visibility))
        return people;
  using asked = loom::cs::get_members_by_room;
  const auto invited = perform(*api_, asked{.room_id = room, .membership = asked::membership_t{asked::membership_values::invite{}}});
  if (!invited)
    return std::nullopt;
  if (!invited->chunk)
    return people;
  using member = loom::ev::m_room_member_content_t;
  const auto is_invited = [](const loom::ev::timeline_event& one) {
    return one.state_key &&
           spl::visit(spl::overloaded{[](const member& content) {
                                        return spl::visit(spl::overloaded{[](member::membership_values::invite) { return true; },
                                                                          [](const auto&) { return false; }},
                                                          content.membership);
                                      },
                                      [](const auto&) { return false; }},
                      one.content.data());
  };
  std::ranges::copy(*invited->chunk | std::views::filter(is_invited) | std::views::transform([](const auto& one) { return *one.state_key; }),
                    std::back_inserter(people));
  return people;
}

// The room's readers now -- its members' devices (readers_of) that pass the
// checks (recipients_of) -- and its session given to those that have not
// got it: over an Olm session where there is one, else one made from a
// one-time key claimed for the device and signed by it.
template <class Sink>
std::optional<std::string> encrypted_account<Sink>::share_room_key(const std::string& room) {
  if (!api_ || !crypto_)
    return std::nullopt;
  // How long the room's key took to give, said where it was slow: a message
  // waits on it before it goes.
  const auto began = std::chrono::steady_clock::now();
  const struct slow_said {
    encrypted_account& of;
    const std::string& room;
    std::chrono::steady_clock::time_point began;
    ~slow_said() {
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
      if (ms > 2000)
        log(of.id_, "{}: its key took {} ms to give", room, ms);
    }
  } said_slow{*this, room, began};
  const auto step = [&](std::string_view what) {
    log(id_, "{}: key: {} after {} ms", room, what,
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
  };
  const auto people = this->readers_of(room);
  step(people ? "members fetched" : "members not fetched");
  if (!people) {
    log(id_, "{}: its members could not be fetched", room);
    return std::nullopt;
  }
  loom::cs::query_keys ask;
  for (const std::string& user : *people)
    ask.body.device_keys.emplace(user, std::vector<std::string>{});
  auto got = perform(*api_, ask);
  step(got ? "devices fetched" : "devices not fetched");
  if (!got) {
    log(id_, "{}: its members' devices could not be fetched: {}", room, got.error().said());
    return std::nullopt;
  }
  for (int waited = 0; waited < 20 && !key_choices_; ++waited)
    this->loop_->sleep(std::chrono::milliseconds(100));
  namespace may = ::mux::plugins::encryption::key_readers;
  const auto chosen = this->readers_chosen(room);
  std::vector<crypto::recipient> readers, refused, asked;
  for (const std::string& user : *people) {
    if (!crypto_->pinned_master(user))
      if (const auto master = crypto::master_of(*got, user))
        crypto_->pin_master(user, *master);
    // This user's own sessions only where vouched for, whatever is chosen:
    // one the server adds to the account gets nothing until it is verified.
    // Someone with no identity of their own (cross-signing) can vouch for
    // none of theirs: not asked about, there is nothing they could do.
    const bool mine = user == id_.address, has_identity = crypto_->pinned_master(user).has_value();
    for (crypto::listed_device& one :
         crypto::devices_of(*got, user, crypto_->pinned_master(user), mine ? std::string_view(crypto_->device_id()) : std::string_view(),
                            crypto_->verified_keys(user))) {
      const bool goes = one.vouched ||
                        (!mine && spl::visit(spl::overloaded{[](may::never) { return false; }, [](may::always) { return true; },
                                                             [&](may::ask) { return !has_identity || this->allowed().contains(user); }},
                                             chosen));
      if (goes) {
        readers.push_back(std::move(one.device));
        continue;
      }
      if (!mine && spl::visit(spl::overloaded{[](may::ask) { return true; }, [](const auto&) { return false; }}, chosen))
        asked.push_back(one.device);
      refused.push_back(std::move(one.device));
    }
  }
  crypto::rotation limits;
  if (const auto kept = state_.joined.find(room); kept != state_.joined.end())
    if (const auto* how = kept->second.state.template content<loom::ev::m_room_encryption_content_t>("m.room.encryption"))
      limits = crypto::rotation_of(how->rotation_period_ms, how->rotation_period_msgs);
  const auto now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const auto plan = crypto_->outbound_for(room, readers, limits, now_ms);
  this->withhold(room, plan.session_id, refused);
  if (!asked.empty())
    this->ask_about(room, plan, std::move(asked), *got);
  if (!plan.to_share.empty() && !this->give_key(room, plan, plan.to_share))
    return std::nullopt;
  return plan.session_id;
}

template <class Sink>
bool encrypted_account<Sink>::give_key(const std::string& room, const crypto::outbound_plan& plan, const std::vector<crypto::recipient>& to) {
  // One-time keys for the devices there is no session with yet.
  loom::cs::claim_keys claim;
  for (const crypto::recipient& one : to)
    if (!crypto_->has_session(one.curve25519))
      claim.body.one_time_keys[one.user][one.device_id] = "signed_curve25519";
  std::map<std::string, std::string> keys_by_curve;
  if (!claim.body.one_time_keys.empty())
    if (auto claimed = perform(*api_, claim))
      for (const crypto::recipient& one : to)
        if (const auto user = claimed->one_time_keys.find(one.user); user != claimed->one_time_keys.end())
          if (const auto device = user->second.find(one.device_id); device != user->second.end())
            for (const auto& [id, key] : device->second)
              if (auto checked = crypto::one_time_key_of(key, one))
                keys_by_curve.insert_or_assign(one.curve25519, std::move(*checked));
  std::map<std::string, std::map<std::string, knot::raw>> messages;
  std::vector<crypto::recipient> given;
  for (const crypto::recipient& one : to) {
    const auto key = keys_by_curve.find(one.curve25519);
    auto sealed = crypto_->room_key_for(one, room, plan,
                                        key == keys_by_curve.end() ? std::nullopt : std::optional<std::string>(key->second));
    if (!sealed) {
      log(id_, "{}: no session with {}'s device {}, which does not get the key", room, one.user, one.device_id);
      continue;
    }
    messages[one.user][one.device_id] = knot::raw{
        knot::to_json_string(crypto::olm_content{.sender_key = crypto_->curve25519(), .ciphertext = {{one.curve25519, *sealed}}})};
    given.push_back(one);
  }
  if (messages.empty())
    return true;
  auto sent = perform(*api_, loom::cs::send_to_device{.event_type = "m.room.encrypted",
                                                      .txn_id = this->transaction(),
                                                      .body = {.messages = std::move(messages)}});
  if (!sent) {
    log(id_, "{}: the room's key could not be sent: {}", room, sent.error().said());
    return false;
  }
  log(id_, "{}: its key sent to {} devices", room, given.size());
  // Noted of the session it is of: another in its place since has yet to be
  // given to them.
  if (crypto_->sending_with(room) == plan.session_id)
    for (const crypto::recipient& one : given)
      crypto_->shared(room, one);
  return true;
}

template <class Sink>
std::set<std::string>& encrypted_account<Sink>::allowed() {
  if (!allowed_) {
    allowed_.emplace();
    if (const auto opened = how_.vault->read_file(this->allowed_file()))
      if (auto read = knot::try_read<std::vector<std::string>>(std::string_view(*opened)))
        allowed_->insert(read->begin(), read->end());
  }
  return *allowed_;
}
template <class Sink>
void encrypted_account<Sink>::keep_allowed() {
  if (!how_.vault->write_file(this->allowed_file(), knot::to_json_string(this->allowed() | std::ranges::to<std::vector>()), true))
    log(id_, "the people allowed on every session could not be kept in {}", this->allowed_file().string());
}
template <class Sink>
void encrypted_account<Sink>::forget_allowed() {
  this->allowed().clear();
  asked_about_.clear();
  this->keep_allowed();
}

template <class Sink>
void encrypted_account<Sink>::ask_about(const std::string& room, const crypto::outbound_plan& plan, std::vector<crypto::recipient> devices,
                                        const loom::cs::query_keys::response& got) {
  auto& left = left_out_[room];
  auto news = devices | std::views::filter([&](const crypto::recipient& one) {
                return std::ranges::none_of(left, [&](const left_out& had) {
                  return had.plan.session_id == plan.session_id && std::ranges::contains(had.devices, one);
                });
              }) | std::ranges::to<std::vector>();
  if (!news.empty()) {
    // The last few sessions of the room's: answered long after, the oldest
    // of what was not sent stays unsent.
    constexpr std::size_t kMostKept = 8;
    if (left.size() >= kMostKept)
      left.erase(left.begin());
    left.push_back({plan, std::move(news)});
  }
  const auto name_of = [&](const crypto::recipient& one) -> std::string {
    if (!got.device_keys)
      return {};
    const auto user = got.device_keys->find(one.user);
    if (user == got.device_keys->end())
      return {};
    const auto device = user->second.find(one.device_id);
    return device != user->second.end() && device->second.unsigned_ ? device->second.unsigned_->device_display_name.value_or("") : std::string();
  };
  auto unasked = devices | std::views::filter([&](const crypto::recipient& one) { return !asked_about_.contains(one.ed25519); }) |
                 std::ranges::to<std::vector>();
  if (unasked.empty())
    return;
  asked_about_.insert_range(unasked | std::views::transform(&crypto::recipient::ed25519));
  sink_(::mux::plugins::encryption::sessions_left_out{
      id_, room, unasked | std::views::transform([&](const crypto::recipient& one) {
                   return ::mux::plugins::encryption::unverified_session{.user = one.user,
                                                                         .device = one.device_id,
                                                                         .name = name_of(one),
                                                                         .owner_verified = crypto_->master_verified(one.user)};
                 }) | std::ranges::to<std::vector>()});
}

template <class Sink>
void encrypted_account<Sink>::allow_unverified(std::set<std::string> users) {
  this->allowed().insert_range(users);
  this->keep_allowed();
  // What they were left out of, given to them now: each room's session as it
  // was at the first message not sent to them.
  this->spawn_guarded([this, users = std::move(users)] {
    if (!api_ || !crypto_)
      return;
    for (auto& [room, left] : std::exchange(left_out_, {})) {
      for (left_out& one : left) {
        auto theirs = one.devices | std::views::filter([&](const crypto::recipient& each) { return users.contains(each.user); }) |
                      std::ranges::to<std::vector>();
        std::erase_if(one.devices, [&](const crypto::recipient& each) { return users.contains(each.user); });
        if (!theirs.empty() && !this->give_key(room, one.plan, theirs))
          one.devices.append_range(theirs);
      }
      std::erase_if(left, [](const left_out& one) { return one.devices.empty(); });
      if (!left.empty())
        left_out_[room].append_range(std::move(left));
    }
  });
}

template <class Sink>
void encrypted_account<Sink>::withhold(const std::string& room, const std::string& session, const std::vector<crypto::recipient>& from) {
  using withheld = loom::ev::m_room_key_withheld_content_t;
  const std::string said = knot::to_json_string(withheld{.algorithm = withheld::algorithm_values::m_megolm_v1_aes_sha2{},
                                                         .room_id = room,
                                                         .session_id = session,
                                                         .sender_key = crypto_->curve25519(),
                                                         .code = withheld::code_values::m_unverified{},
                                                         .reason = "This session is not verified by its owner."});
  std::map<std::string, std::map<std::string, knot::raw>> messages;
  for (const crypto::recipient& one : from)
    if (withheld_from_.emplace(session, one.ed25519).second)
      messages[one.user][one.device_id] = knot::raw{said};
  if (messages.empty())
    return;
  // Beside the message, which does not wait for it.
  this->spawn_guarded([this, messages = std::move(messages)]() mutable {
    if (api_ && !perform(*api_, loom::cs::send_to_device{.event_type = "m.room_key.withheld", .txn_id = this->transaction(),
                                                         .body = {.messages = std::move(messages)}}))
      log(id_, "sessions left out could not be told why");
  });
}

// A room key offered: the sender's devices asked of the server, and the key
// taken only where the Olm session it came over is one of them, signed by
// itself, and the ed25519 key the payload claimed is that device's. The
// to-device sender is the server's word: a server (or a device it made up)
// otherwise hands over a session of its own as anyone's (review 4, H1).
template <class Sink>
void encrypted_account<Sink>::vet_room_key(const crypto::room_key_offer& offer, int tries) {
  const std::string& user = offer.from.sender;
  auto got = perform(*api_, loom::cs::query_keys{.body = {.device_keys = {{user, {}}}}});
  if (!got) {
    log(id_, "room key from {} not taken yet: their devices could not be fetched: {}", user, got.error().said());
    if (tries + 1 < kMostVettings)
      unvetted_.push_back({offer, tries + 1});
    return;
  }
  const auto device = crypto::device_of(*got, user, offer.from.sender_key, crypto_->pinned_master(user));
  if (!device) {
    log(id_, "room key from {} refused: no device of theirs, signed by itself, has the key it came with", user);
    return;
  }
  if (device->master && !crypto_->pinned_master(user))
    crypto_->pin_master(user, *device->master);
  // Their master key is not the one first seen: said once, plainly -- a
  // server that swaps it is making their devices its own (review 6).
  if (const auto pinned = crypto_->pinned_master(user);
      device->master && pinned && *pinned != *device->master && identity_changed_.emplace(user).second)
  {
    sink_(change::refused{id_, std::format("{}'s encryption identity changed. Their messages are marked as from an "
                                           "unverified device until it is verified.",
                                           user)});
    this->tell_trust(user);
  }
  // Cross-signed, or verified here by comparing emoji.
  crypto::device_identity trusted = *device;
  trusted.cross_signed = device->cross_signed || std::ranges::contains(crypto_->verified_keys(user), device->ed25519);
  if (!crypto_->accept_room_key(offer, trusted)) {
    log(id_, "room key from {} ({}) not taken", user, device->device_id);
    return;
  }
  log(id_, "room key from {} ({}){}", user, device->device_id, device->cross_signed ? "" : ", unverified device");
  // What came before it, read now.
  this->decrypt_waiting(offer.key.session_id);
}

// A changed identity first -- whatever was verified was the old one; then
// verified, by emoji (a device of theirs) or their master key; else not.
template <class Sink>
void encrypted_account<Sink>::tell_trust(std::string user) {
  if (!crypto_)
    return;
  trust_t now = trust::unverified{};
  if (identity_changed_.contains(user))
    now = trust::changed{};
  else if (crypto_->master_verified(user) || !crypto_->verified_keys(user).empty())
    now = trust::verified{};
  sink_(change::trust_changed{id_, std::move(user), std::move(now)});
}

template <class Sink>
void encrypted_account<Sink>::request_secrets(const std::string& device) {
  if (!api_ || !crypto_)
    return;
  for (const auto& [name, at] : crypto::kSecretNames) {
    const std::string request = this->transaction();
    secrets_asked_.insert_or_assign(request, crypto::secret_name_at(at));
    std::map<std::string, std::map<std::string, knot::raw>> messages;
    messages[id_.address][device] = knot::raw{knot::to_json_string(crypto::secret_request_part{
        .name = std::string(name), .requesting_device_id = crypto_->device_id(), .request_id = request})};
    (void)perform(*api_, loom::cs::send_to_device{.event_type = "m.secret.request", .txn_id = this->transaction(),
                                                  .body = {.messages = std::move(messages)}});
  }
  // And the key read mentions are sealed under, mux's own (not one of
  // loom's names): asked the same way, kept apart.
  {
    const std::string request = this->transaction();
    mentions_key_asked_.insert(request);
    std::map<std::string, std::map<std::string, knot::raw>> messages;
    messages[id_.address][device] = knot::raw{knot::to_json_string(crypto::secret_request_part{
        .name = "net.mux.mentions_key", .requesting_device_id = crypto_->device_id(), .request_id = request})};
    (void)perform(*api_, loom::cs::send_to_device{.event_type = "m.secret.request", .txn_id = this->transaction(),
                                                  .body = {.messages = std::move(messages)}});
  }
  log(id_, "asked {} for the cross-signing keys, the backup key and the mentions key", device);
}

// A secret given: taken only as the answer to one asked here, from this
// user, from a device of theirs verified here by emoji. The three
// cross-signing keys, together, checked against the master key the server
// lists, kept, and this device signed with them; the backup's key, the
// backup restored.
template <class Sink>
void encrypted_account<Sink>::secret_in(const crypto::secret_got& got) {
  if (!api_ || !crypto_)
    return;
  // The mentions key: kept, where it is one, from a session verified here.
  if (mentions_key_asked_.contains(got.request_id)) {
    if (got.sender != id_.address || !std::ranges::contains(crypto_->verified_keys(id_.address), got.ed25519))
      return;
    mentions_key_asked_.erase(got.request_id);
    if (auto bytes = crypto::from_base64(got.secret); bytes && bytes->size() == 32) {
      this->keep_mentions_key(std::move(*bytes));
      log(id_, "the mentions key given by another session of yours");
    }
    return;
  }
  const auto asked = secrets_asked_.find(got.request_id);
  if (asked == secrets_asked_.end() || got.sender != id_.address)
    return;
  if (!std::ranges::contains(crypto_->verified_keys(id_.address), got.ed25519)) {
    log(id_, "a secret refused: not from a session of yours verified here");
    return;
  }
  const crypto::secret_name_t which = asked->second;
  secrets_asked_.erase(asked);
  spl::visit(spl::overloaded{[&](crypto::secret_name::master) { secrets_got_.master = got.secret; },
                                   [&](crypto::secret_name::self_signing) { secrets_got_.self_signing = got.secret; },
                                   [&](crypto::secret_name::user_signing) { secrets_got_.user_signing = got.secret; },
                                   [&](crypto::secret_name::backup) {
                                     const std::size_t restored = this->restore_backup(got.secret);
                                     log(id_, "the backup key given: {} room keys restored", restored);
                                   }},
                which);
  if (!secrets_got_.master || !secrets_got_.self_signing || !secrets_got_.user_signing)
    return;
  const crypto::cross_signing_secrets secrets{.master = *secrets_got_.master, .self_signing = *secrets_got_.self_signing,
                                              .user_signing = *secrets_got_.user_signing};
  auto listed = this->keys_of(id_.address);
  const auto server_master = listed ? crypto::master_of(*listed, id_.address) : std::nullopt;
  if (!server_master || crypto::detail::ed25519_public(secrets.master) != server_master) {
    sink_(change::refused{id_, "The cross-signing keys your other session gave are not the ones your account has."});
    return;
  }
  crypto_->keep_cross_signing(secrets);
  crypto_->verify_master(id_.address, *server_master);
  if (listed->device_keys)
    if (const auto own = listed->device_keys->find(id_.address); own != listed->device_keys->end())
      if (const auto device = own->second.find(crypto_->device_id()); device != own->second.end())
        this->cross_sign_device(device->second);
  secrets_got_ = {};
  sink_(change::notice{id_, "Verified",
                       "Your other session gave this one your cross-signing keys: it has signed itself with them, and "
                       "the people you talk to see it as yours."});
}

// A secret asked by one of this user's own other sessions: given where this
// device has it and the asker is a device of theirs verified here by emoji
// -- over Olm, a session with it opened from its one-time key where none is.
template <class Sink>
void encrypted_account<Sink>::secret_request_in(const std::string& sender, const loom::ev::m_secret_request_content_t& content) {
  if (!api_ || !crypto_ || sender != id_.address || content.requesting_device_id == crypto_->device_id() || !content.name)
    return;
  const bool asking = spl::visit(spl::overloaded{[](loom::ev::m_secret_request_content_t::action_values::request_) { return true; },
                                                       [](const auto&) { return false; }},
                                    content.action);
  if (!asking)
    return;
  // The secret asked for, as this device has it: one of loom's names, or
  // mux's own mentions key -- told apart where the name comes in.
  const auto keys = crypto_->cross_signing_keys();
  const auto which = crypto::secret_name_of(*content.name);
  std::optional<std::string> secret;
  if (which && keys)
    secret = spl::visit(spl::overloaded{[&](crypto::secret_name::master) { return std::optional<std::string>(keys->master); },
                                        [&](crypto::secret_name::self_signing) { return std::optional<std::string>(keys->self_signing); },
                                        [&](crypto::secret_name::user_signing) { return std::optional<std::string>(keys->user_signing); },
                                        [](crypto::secret_name::backup) { return std::optional<std::string>(); }},
                        *which);
  else if (!which)
    spl::visit(spl::overloaded{[&](own_secret::mentions_key) {
                                 if (this->mentions_key())
                                   secret = spl::bytes::base64_text(*this->mentions_key());
                               },
                               [](own_secret::other) {}},
               own_secret_of(*content.name));
  if (!secret)
    return;
  auto got = this->keys_of(id_.address);
  if (!got)
    return;
  const auto mine = crypto::recipients_of(*got, id_.address, crypto_->pinned_master(id_.address), std::string_view(),
                                          crypto_->verified_keys(id_.address));
  const auto device = std::ranges::find(mine, content.requesting_device_id, &crypto::recipient::device_id);
  if (device == mine.end() || !std::ranges::contains(crypto_->verified_keys(id_.address), device->ed25519)) {
    log(id_, "{} asked for {}: not a session of yours verified here, not given", content.requesting_device_id, *content.name);
    return;
  }
  std::optional<std::string> one_time_key;
  if (!crypto_->has_session(device->curve25519)) {
    loom::cs::claim_keys claim;
    claim.body.one_time_keys[id_.address][device->device_id] = "signed_curve25519";
    if (auto claimed = perform(*api_, claim))
      if (const auto by_user = claimed->one_time_keys.find(id_.address); by_user != claimed->one_time_keys.end())
        if (const auto by_device = by_user->second.find(device->device_id); by_device != by_user->second.end())
          for (const auto& [id, raw] : by_device->second)
            if (!one_time_key)
              one_time_key = crypto::one_time_key_of(raw, *device);
  }
  const auto sealed = crypto_->secret_for(*device, content.request_id, *secret, one_time_key);
  if (!sealed)
    return;
  std::map<std::string, std::map<std::string, knot::raw>> messages;
  messages[id_.address][device->device_id] = knot::raw{
      knot::to_json_string(crypto::olm_content{.sender_key = crypto_->curve25519(), .ciphertext = {{device->curve25519, *sealed}}})};
  if (perform(*api_, loom::cs::send_to_device{.event_type = "m.room.encrypted", .txn_id = this->transaction(),
                                              .body = {.messages = std::move(messages)}}))
    log(id_, "{} given to your session {}", *content.name, device->device_id);
}

template <class Sink>
void encrypted_account<Sink>::tell_devices(std::string user) {
  if (!api_ || !crypto_)
    return;
  auto got = this->keys_of(user);
  if (!got || !got->device_keys)
    return;
  const auto theirs = got->device_keys->find(user);
  if (theirs == got->device_keys->end())
    return;
  const auto verified_here = crypto_->verified_keys(user);
  std::vector<change::device_view> devices;
  for (const auto& [id, info] : theirs->second) {
    const auto curve = info.keys.find("curve25519:" + id);
    const auto identity = curve == info.keys.end() ? std::nullopt
                                                   : crypto::device_of(*got, user, curve->second, crypto_->pinned_master(user));
    devices.push_back({.id = id,
                       .name = info.unsigned_ && info.unsigned_->device_display_name ? *info.unsigned_->device_display_name : std::string(),
                       .verified = identity && (identity->cross_signed || std::ranges::contains(verified_here, identity->ed25519))});
  }
  sink_(change::devices_listed{id_, std::move(user), std::move(devices)});
}

template <class Sink>
auto encrypted_account<Sink>::own_sessions_now() -> std::optional<std::vector<own_session>> {
  auto got = this->keys_of(id_.address);
  if (!got || !got->device_keys)
    return std::nullopt;
  const auto mine = got->device_keys->find(id_.address);
  if (mine == got->device_keys->end())
    return std::nullopt;
  const auto verified_here = crypto_->verified_keys(id_.address);
  const auto trusted = [&](const std::string& id, const auto& info) {
    const auto curve = info.keys.find("curve25519:" + id);
    const auto identity = curve == info.keys.end()
                              ? std::nullopt
                              : crypto::device_of(*got, id_.address, curve->second, crypto_->pinned_master(id_.address));
    return identity && (identity->cross_signed || std::ranges::contains(verified_here, identity->ed25519));
  };
  return mine->second | std::views::transform([&](const auto& each) {
           const auto& [id, info] = each;
           return own_session{.id = id,
                              .name = info.unsigned_ && info.unsigned_->device_display_name ? *info.unsigned_->device_display_name : id,
                              .trusted = trusted(id, info)};
         }) | std::ranges::to<std::vector>();
}

template <class Sink>
void encrypted_account<Sink>::check_own_sessions() {
  if (!api_ || !crypto_)
    return;
  const auto all = this->own_sessions_now();
  if (!all)
    return;
  const auto file = std::filesystem::path(this->kept_file()).concat(".sessions-told");
  sessions_told told;
  if (const auto opened = how_.vault->read_file(file))
    if (auto read = knot::try_read<sessions_told>(std::string_view(*opened)))
      told = std::move(*read);
  const std::string device = crypto_->device_id();
  const auto here = std::ranges::find(*all, device, &own_session::id);
  const bool this_one = here != all->end() && here->trusted;
  const auto others = (*all) | std::views::filter([&](const own_session& one) {
                        return one.id != device && !one.trusted && !std::ranges::contains(told.others, one.id);
                      }) | std::ranges::to<std::vector>();
  bool changed = false;
  if (!this_one && !std::ranges::contains(told.unverified_here, device)) {
    sink_(change::notice{id_, "Verify this session",
                         "Verify this session to allow it to read your message history, and so that others can trust "
                         "what it sends: verify it with emoji from another session of yours (Sessions), or restore "
                         "with your recovery key (Sessions, Device verification)."});
    told.unverified_here.push_back(device);
    changed = true;
  }
  if (!others.empty()) {
    sink_(change::notice{id_, "New login. Was this you?",
                         std::format("Not verified: {}. Verify each from Sessions -- or sign it out, if it was not you.",
                                     others | std::views::transform(&own_session::name) | std::views::join_with(std::string_view(", ")) |
                                         std::ranges::to<std::string>())});
    std::ranges::copy(others | std::views::transform(&own_session::id), std::back_inserter(told.others));
    changed = true;
  }
  if (changed && !how_.vault->write_file(file, knot::to_json_string(told), true))
    log(id_, "what the sessions were told could not be kept in {}", file.string());
}

template <class Sink>
void encrypted_account<Sink>::withheld_in(const loom::ev::m_room_key_withheld_content_t& content) {
  if (!content.session_id)
    return;
  using codes = loom::ev::m_room_key_withheld_content_t::code_values;
  const std::string said = spl::visit(
      spl::overloaded{
          [](codes::m_unverified) { return std::string("🔒 You don't have access to this message: the sender does not trust this session (it is not verified)."); },
          [](codes::m_blacklisted) { return std::string("🔒 You don't have access to this message: the sender has blocked this session."); },
          [](codes::m_unauthorised) { return std::string("🔒 You don't have access to this message."); },
          [](codes::m_history_not_shared) { return std::string("🔒 You don't have access to this message: it was sent before you joined."); },
          [](codes::m_unavailable) { return std::string("🔒 Unable to decrypt message: its key could not be sent."); },
          [](codes::m_no_olm) { return std::string("🔒 Unable to decrypt message: the sender could not reach this session."); },
          [](const std::string&) { return std::string("🔒 Unable to decrypt message."); }},
      content.code);
  withheld_.insert_or_assign(*content.session_id, said);
  if (const auto kept = undecrypted_.find(*content.session_id); kept != undecrypted_.end())
    for (const undecrypted_event& one : kept->second)
      sink_(change::message_added{message{.in = one.in,
                                          .id = one.event.event_id,
                                          .sender = one.event.sender,
                                          .at = std::chrono::sys_time<std::chrono::milliseconds>(
                                              std::chrono::milliseconds(one.event.origin_server_ts)),
                                          .body = {said, std::nullopt},
                                          .outgoing = one.event.sender == id_.address},
                                  placement::aside{}});
}

template <class Sink>
void encrypted_account<Sink>::accept_identity(std::string user) {
  if (!api_ || !crypto_)
    return;
  auto got = this->keys_of(user);
  const auto master = got ? crypto::master_of(*got, user) : std::nullopt;
  if (!master)
    return;
  crypto_->accept_master(user, *master);
  identity_changed_.erase(user);
  this->tell_trust(std::move(user));
}

template <class Sink>
void encrypted_account<Sink>::set_mentions_sharing(bool shared, bool sealed) {
  how_.mentions_shared = shared;
  how_.mentions_sealed = sealed;
  mentions_key_missing_told_ = false;
}

template <class Sink>
std::filesystem::path encrypted_account<Sink>::mentions_key_file() const {
  return std::filesystem::path(this->kept_file()).concat(".mentions-key");
}

template <class Sink>
const std::optional<std::vector<std::uint8_t>>& encrypted_account<Sink>::mentions_key() {
  if (!mentions_key_read_) {
    mentions_key_read_ = true;
    if (const auto opened = how_.vault->read_file(this->mentions_key_file()))
      if (auto bytes = crypto::from_base64(*opened); bytes && bytes->size() == 32)
        mentions_key_ = std::move(*bytes);
  }
  return mentions_key_;
}

template <class Sink>
void encrypted_account<Sink>::keep_mentions_key(std::vector<std::uint8_t> key) {
  if (!how_.vault->write_file(this->mentions_key_file(), spl::bytes::base64_text(key), true))
    log(id_, "the key read mentions are sealed under could not be kept in {}", this->mentions_key_file().string());
  mentions_key_ = std::move(key);
  mentions_key_read_ = true;
}

template <class Sink>
void encrypted_account<Sink>::mentions_from(const conversation_id& in, const mentions_read& read) {
  if (!how_.mentions_shared)
    return;
  std::vector<std::string> seen;
  if (read.seen) {
    seen = *read.seen;
  } else if (read.sealed) {
    const auto& key = this->mentions_key();
    if (!key)
      return;
    const crypto::sealed_secret sealed{.iv = read.sealed->iv, .ciphertext = read.sealed->ciphertext, .mac = read.sealed->mac};
    // What opens is plaintext come in as text: read once, here.
    const auto opened = crypto::detail::open_secret(*key, mentions_sealed_for(in.id), sealed);
    if (!opened)
      return;
    auto list = knot::try_read<std::vector<std::string>>(std::string_view(*opened));
    if (!list)
      return;
    seen = std::move(*list);
  }
  mentions_remote_[in.id].insert(seen.begin(), seen.end());
  if (!seen.empty())
    sink_(change::marks_seen{in, std::move(seen)});
}

template <class Sink>
void encrypted_account<Sink>::share_marks_seen(std::string room, std::vector<std::string> seen) {
  if (!how_.mentions_shared || !api_)
    return;
  auto& remote = mentions_remote_[room];
  const auto news = [&](const std::string& one) { return !remote.contains(one); };
  if (std::ranges::none_of(seen, news))
    return;
  // What the server has, then what is news to it: the oldest let go past
  // the most a list keeps.
  std::vector<std::string> all(remote.begin(), remote.end());
  std::ranges::copy_if(seen, std::back_inserter(all), news);
  if (all.size() > kMentionsShared)
    all.erase(all.begin(), all.end() - static_cast<std::ptrdiff_t>(kMentionsShared));
  mentions_read body;
  if (how_.mentions_sealed) {
    const auto& key = this->mentions_key();
    if (!key) {
      if (!std::exchange(mentions_key_missing_told_, true))
        sink_(change::notice{id_, "Read mentions not synced",
                             "They are to be sealed, and this session has no key for them yet. Restore with the recovery "
                             "key (Accounts, Encryption) once, and they go from then on -- or turn sealing off."});
      return;
    }
    const crypto::sealed_secret sealed = crypto::detail::seal_secret(*key, mentions_sealed_for(room), knot::to_json_string(all));
    body.sealed = mentions_read::sealed_t{.iv = sealed.iv, .ciphertext = sealed.ciphertext, .mac = sealed.mac};
  } else {
    body.seen = all;
  }
  remote.insert(seen.begin(), seen.end());
  this->spawn_guarded([this, room = std::move(room), text = knot::to_json_string(body)] {
    if (!api_)
      return;
    if (!perform(*api_, loom::cs::set_account_data_per_room{.user_id = id_.address, .room_id = room,
                                                              .type = std::string(kMentionsRead), .body = knot::raw{text}}))
      log(id_, "the mentions read in {} could not be shared", room);
  });
}

}  // namespace mux::proto::matrix::client
