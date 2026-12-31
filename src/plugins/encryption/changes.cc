// SPDX-License-Identifier: AGPL-3.0-only
// mux.plugin.encryption.changes -- What an encrypted account tells the
// program of its own: an emoji verification, as it goes -- joined into
// mux::change_t (mux.plugins.changes), and taken by the plugin's part.
// Light: under mux.core, on its ids alone.
export module mux.plugin.encryption.changes;

import std;
import mux.core.ids;

export namespace mux::plugins::encryption {

struct verification_changed {
  account_id by;
  std::string txn;
  std::string user;
  std::string device;
  verification_step_t step;
};

// An account's encryption started: it is to be told whom its chats' keys may
// go to (chosen_readers, in the plugin's types). Until it is, only to
// sessions their owners vouch for.
struct key_choices_wanted {
  account_id by;
};

// A session its owner does not vouch for -- not signed with their identity,
// nor verified here -- as the user is shown it; and whether they had verified
// its owner, where such a session is what verifying is to catch.
struct unverified_session {
  std::string user;
  std::string device;
  std::string name;
  bool owner_verified = false;
  friend bool operator==(const unverified_session&, const unverified_session&) = default;
};
// Sessions a message to a room was not sent to for that: asked about.
struct sessions_left_out {
  account_id by;
  std::string room;
  std::vector<unverified_session> sessions;
};

using changes = mux::change_list<verification_changed, key_choices_wanted, sessions_left_out>;

inline std::string describe(const verification_changed& one) {
  return std::format("verifying {} {}: {}", one.user, one.device, one.txn);
}
inline std::string describe(const key_choices_wanted&) { return "whom its chats' keys may go to, wanted"; }
inline std::string describe(const sessions_left_out& one) {
  return std::format("{} unverified sessions left out of {}", one.sessions.size(), one.room);
}

}  // namespace mux::plugins::encryption
