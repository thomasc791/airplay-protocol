#include "hal/mdns.hpp"

#include <avahi-client/client.h>
#include <avahi-client/publish.h>
#include <avahi-common/error.h>
#include <avahi-common/thread-watch.h>

Mdns::Mdns(std::vector<Service> services) : services_(std::move(services)), poll_(avahi_threaded_poll_new()) {
  if (!poll_)
    return;
  int error = 0;
  client_ = avahi_client_new(
      avahi_threaded_poll_get(poll_), AVAHI_CLIENT_NO_FAIL,
      [](AvahiClient *c, AvahiClientState state, void *self) {
        auto *m = static_cast<Mdns *>(self);
        if (state == AVAHI_CLIENT_S_RUNNING)
          m->publish(c);
        else if ((state == AVAHI_CLIENT_S_COLLISION || state == AVAHI_CLIENT_S_REGISTERING) && m->group_)
          avahi_entry_group_reset(m->group_);
        else if (state == AVAHI_CLIENT_CONNECTING)
          m->group_ = nullptr;
        else if (state == AVAHI_CLIENT_FAILURE)
          LOG("mDNS", "Avahi failure: %s", avahi_strerror(avahi_client_errno(c)));
      },
      this, &error);
  if (!client_)
    LOG("mDNS", "Cannot create Avahi client: %s", avahi_strerror(error));
  avahi_threaded_poll_start(poll_);
}

Mdns::~Mdns() {
  if (!poll_)
    return;
  avahi_threaded_poll_stop(poll_);
  if (client_)
    avahi_client_free(client_);
  avahi_threaded_poll_free(poll_);
}

void Mdns::publish(AvahiClient *client) {
  if (!group_)
    group_ = avahi_entry_group_new(client, nullptr, nullptr);
  if (!group_ || !avahi_entry_group_is_empty(group_))
    return;
  for (auto &s : services_) {
    AvahiStringList *txt = nullptr;
    for (auto &t : s.txt)
      txt = avahi_string_list_add(txt, t.c_str());
    int err = avahi_entry_group_add_service_strlst(group_, AVAHI_IF_UNSPEC, AVAHI_PROTO_UNSPEC, AvahiPublishFlags(0),
                                                   s.name.c_str(), s.type.c_str(), nullptr, nullptr, s.port, txt);
    avahi_string_list_free(txt);
    if (err < 0)
      LOG("mDNS", "Cannot add %s: %s", s.type.c_str(), avahi_strerror(err));
    else
      LOG("mDNS", "Publishing %s on port %u", s.type.c_str(), unsigned(s.port));
  }
  avahi_entry_group_commit(group_);
}
