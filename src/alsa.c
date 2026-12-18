// SPDX-FileCopyrightText: 2022-2025 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <sys/inotify.h>
#include <alsa/sound/uapi/tlv.h>

#include "alsa.h"
#include "optional-state.h"
#include "scarlett2.h"
#include "scarlett2-firmware.h"
#include "scarlett4-firmware.h"
#include "scarlett2-ioctls.h"
#include "stringhelper.h"
#include "window-iface.h"
#include "optional-controls.h"
#include "custom-names.h"
#include "port-enable.h"
#include "stereo-link.h"
#include "dsp-state.h"
#include "hw-io-availability.h"
#include "presets.h"

#define MAJOR_HWDEP_VERSION_SCARLETT2 1
#define MAJOR_HWDEP_VERSION_FCP 2

#define MAX_TLV_RANGE_SIZE 1024

// TLV type for channel labels
#ifndef SNDRV_CTL_TLVT_FCP_CHANNEL_LABELS
#define SNDRV_CTL_TLVT_FCP_CHANNEL_LABELS 0x110
#endif

// names for the port categories
const char *port_category_names[PC_COUNT] = {
  NULL,
  "Hardware Outputs",
  "Mixer Inputs",
  "DSP Inputs",
  "PCM Inputs"
};

// short names for the port categories (for debug output)
const char *port_category_short_names[PC_COUNT] = {
  "OFF",
  "HW",
  "MIX",
  "DSP",
  "PCM"
};

// names for the hardware types
const char *hw_type_names[HW_TYPE_COUNT] = {
  "Analogue",
  "S/PDIF",
  "ADAT",
  "Dante"
};

// global array of cards
static GArray *alsa_cards;

// static fd and wd for ALSA inotify
static int inotify_fd, inotify_wd;

struct reopen_callback {
  ReOpenCallback *callback;
  void           *data;
};

// hash table for cards being rebooted
GHashTable *reopen_callbacks;

// forward declaration
void alsa_elem_change(struct alsa_elem *elem);

void fatal_alsa_error(const char *msg, int err) {
  fprintf(stderr, "%s: %s\n", msg, snd_strerror(err));
  exit(1);
}

//
// functions to locate elements or get information about them
//

// return the element with the exact matching name
struct alsa_elem *get_elem_by_name(GPtrArray *elems, const char *name) {
  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->card)
      continue;

    if (strcmp(elem->name, name) == 0)
      return elem;
  }

  return NULL;
}

// return the first element with a name starting with the given prefix
struct alsa_elem *get_elem_by_prefix(GPtrArray *elems, const char *prefix) {
  int prefix_len = strlen(prefix);

  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->card)
      continue;

    if (strncmp(elem->name, prefix, prefix_len) == 0)
      return elem;
  }

  return NULL;
}

// return the first element with a name containing the given substring
struct alsa_elem *get_elem_by_substr(GPtrArray *elems, const char *substr) {
  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->card)
      continue;

    if (strstr(elem->name, substr))
      return elem;
  }

  return NULL;
}

// find the maximum number in the matching elements
// search by element name prefix and substring
// e.g. get_max_elem_by_name(elems, "Line", "Pad Capture Switch")
// will return 8 when the last pad capture switch is
// "Line In 8 Pad Capture Switch"
int get_max_elem_by_name(
  GPtrArray *elems,
  const char *prefix,
  const char *needle
) {
  int max = 0;
  int l = strlen(prefix);

  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);
    int num;

    if (!elem->card)
      continue;

    if (strncmp(elem->name, prefix, l) != 0)
      continue;

    if (!strstr(elem->name, needle))
      continue;

    num = get_num_from_string(elem->name);
    if (num > max)
      max = num;
  }

  return max;
}

// add a callback to the list of callbacks for this element
void alsa_elem_add_callback(
  struct alsa_elem *elem,
  AlsaElemCallback *callback,
  void             *data,
  GDestroyNotify    destroy
) {
  struct alsa_elem_callback *cb = calloc(1, sizeof(struct alsa_elem_callback));

  cb->callback = callback;
  cb->data = data;
  cb->destroy = destroy;

  elem->callbacks = g_list_append(elem->callbacks, cb);
}

void alsa_elem_remove_callbacks_by_data(struct alsa_elem *elem, void *data) {
  if (!elem || !elem->callbacks)
    return;

  GList *l = elem->callbacks;
  while (l) {
    GList *next = l->next;
    struct alsa_elem_callback *cb = l->data;

    if (cb && cb->data == data) {
      if (cb->destroy)
        cb->destroy(cb->data);
      free(cb);
      elem->callbacks = g_list_delete_link(elem->callbacks, l);
    }

    l = next;
  }
}

//
// alsa snd_ctl_elem_*() mediation functions
// for simulated elements, fake the ALSA element
// for real elements, pass through to snd_ctl_elem*()
//

// get the element type
int alsa_get_elem_type(struct alsa_elem *elem) {
  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  return snd_ctl_elem_info_get_type(elem_info);
}

// get the element name
char *alsa_get_elem_name(struct alsa_elem *elem) {
  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  const char *name = snd_ctl_elem_info_get_name(elem_info);
  return strdup(name);
}

// get the element's ALSA control index (the "index" in its id)
static int alsa_get_elem_ctl_index(struct alsa_elem *elem) {
  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  return snd_ctl_elem_info_get_index(elem_info);
}

// get the element value
// boolean, enum, or int all returned as long ints
long alsa_get_elem_value(struct alsa_elem *elem) {
  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated)
    return elem->value;

  snd_ctl_elem_value_t *elem_value;

  snd_ctl_elem_value_alloca(&elem_value);
  snd_ctl_elem_value_set_numid(elem_value, elem->numid);
  snd_ctl_elem_read(elem->card->handle, elem_value);

  int type = elem->type;
  if (type == SND_CTL_ELEM_TYPE_BOOLEAN) {
    return snd_ctl_elem_value_get_boolean(elem_value, elem->index);
  } else if (type == SND_CTL_ELEM_TYPE_ENUMERATED) {
    return snd_ctl_elem_value_get_enumerated(elem_value, elem->index);
  } else if (type == SND_CTL_ELEM_TYPE_INTEGER) {
    return snd_ctl_elem_value_get_integer(elem_value, elem->index);
  } else {
    fprintf(
      stderr,
      "internal error: elem %s (%d) type %d not bool/enum/int\n",
      elem->name,
      elem->numid,
      elem->type
    );
    return 0;
  }
}

// idle callback to trigger element change
static gboolean alsa_elem_change_idle(gpointer user_data) {
  struct alsa_elem *elem = user_data;
  elem->pending_idle = 0;
  alsa_elem_change(elem);
  return G_SOURCE_REMOVE;
}

// for elements with multiple int values, return all the values
// the int array returned needs to be freed by the caller
long *alsa_get_elem_int_values(struct alsa_elem *elem) {
  long *values = calloc(elem->count, sizeof(long));

  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated) {
    if (elem->values)
      memcpy(values, elem->values, elem->count * sizeof(long));
    return values;
  }

  snd_ctl_elem_value_t *elem_value;

  snd_ctl_elem_value_alloca(&elem_value);

  // a joined Level Meter: read each part into its slice
  if (elem->meter_n_parts > 1) {
    int offset = 0;

    for (int p = 0; p < elem->meter_n_parts; p++) {
      snd_ctl_elem_value_set_numid(elem_value, elem->meter_part_numid[p]);
      snd_ctl_elem_read(elem->card->handle, elem_value);

      for (int i = 0; i < elem->meter_part_count[p]; i++)
        values[offset + i] = snd_ctl_elem_value_get_integer(elem_value, i);
      offset += elem->meter_part_count[p];
    }
    return values;
  }

  snd_ctl_elem_value_set_numid(elem_value, elem->numid);
  snd_ctl_elem_read(elem->card->handle, elem_value);

  for (int i = 0; i < elem->count; i++)
    values[i] = snd_ctl_elem_value_get_integer(elem_value, i);

  return values;
}

// set multiple int values for an element (e.g., biquad coefficients)
void alsa_set_elem_int_values(
  struct alsa_elem *elem, const long *values, int count
) {
  int n = count < elem->count ? count : elem->count;
  size_t size = n * sizeof(long);

  // Allocate cache on first use
  if (!elem->values)
    elem->values = calloc(elem->count, sizeof(long));

  // Skip if unchanged
  if (memcmp(elem->values, values, size) == 0)
    return;

  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated) {
    memcpy(elem->values, values, size);
    if (!elem->pending_idle)
      elem->pending_idle =
        g_idle_add(alsa_elem_change_idle, elem);
    return;
  }

  // Don't update cache here - let ALSA callback do it so callbacks fire

  snd_ctl_elem_value_t *elem_value;

  snd_ctl_elem_value_alloca(&elem_value);
  snd_ctl_elem_value_set_numid(elem_value, elem->numid);

  for (int i = 0; i < n; i++)
    snd_ctl_elem_value_set_integer(elem_value, i, values[i]);

  snd_ctl_elem_write(elem->card->handle, elem_value);
}

// set the element value
// boolean, enum, or int all set from long ints
void alsa_set_elem_value(struct alsa_elem *elem, long value) {
  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated) {
    if (elem->value != value) {
      elem->value = value;
      alsa_elem_change(elem);
    }
    return;
  }

  snd_ctl_elem_value_t *elem_value;

  snd_ctl_elem_value_alloca(&elem_value);
  snd_ctl_elem_value_set_numid(elem_value, elem->numid);
  snd_ctl_elem_read(elem->card->handle, elem_value);

  int type = elem->type;
  if (type == SND_CTL_ELEM_TYPE_BOOLEAN) {
    snd_ctl_elem_value_set_boolean(elem_value, elem->index, value);
  } else if (type == SND_CTL_ELEM_TYPE_ENUMERATED) {
    snd_ctl_elem_value_set_enumerated(elem_value, elem->index, value);
  } else if (type == SND_CTL_ELEM_TYPE_INTEGER) {
    snd_ctl_elem_value_set_integer(elem_value, elem->index, value);
  } else {
    fprintf(
      stderr,
      "internal error: elem %s (%d) type %d not bool/enum/int\n",
      elem->name,
      elem->numid,
      elem->type
    );
    return;
  }

  snd_ctl_elem_write(elem->card->handle, elem_value);
}

// return whether the element can be modified (is writable)
int alsa_get_elem_writable(struct alsa_elem *elem) {
  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated)
    return elem->is_writable;

  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  // An output's volume and mute are read-only while the output is
  // under hardware (knob) control. Decided from the switch itself:
  // a driver may only lock the control, and a lock raises no event, so
  // its state can lag the switch.
  if (elem->sw_hw_elem)
    return snd_ctl_elem_info_is_writable(elem_info) &&
           !alsa_get_elem_value(elem->sw_hw_elem);

  return snd_ctl_elem_info_is_writable(elem_info) &&
         !snd_ctl_elem_info_is_locked(elem_info);
}

// return whether the element is volatile (can change without
// notification)
int alsa_get_elem_volatile(struct alsa_elem *elem) {
  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated)
    return elem->is_volatile;

  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  return snd_ctl_elem_info_is_volatile(elem_info);
}

// get the number of values this element has
// (most are just 1; the levels element is the exception)
int alsa_get_elem_count(struct alsa_elem *elem) {
  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  return snd_ctl_elem_info_get_count(elem_info);
}

// get the integer element's min and max values
static void alsa_get_elem_int_range(struct alsa_elem *elem) {
  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  elem->min_val = snd_ctl_elem_info_get_min(elem_info);
  elem->max_val = snd_ctl_elem_info_get_max(elem_info);
}

// get the number of items this enum element has
int alsa_get_item_count(struct alsa_elem *elem) {
  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated)
    return elem->item_count;

  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  return snd_ctl_elem_info_get_items(elem_info);
}

// get the name of an item of the given enum element
char *alsa_get_item_name(struct alsa_elem *elem, int i) {
  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated)
    return strdup(elem->item_names[i]);

  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info_set_item(elem_info, i);
  snd_ctl_elem_info(elem->card->handle, elem_info);

  const char *name = snd_ctl_elem_info_get_item_name(elem_info);
  return strdup(name);
}

// get the bytes data from a BYTES element
// returns pointer to data and sets *size to the data size
// for simulated elements, returns the stored bytes_value
// for real elements, reads from ALSA and caches in elem->bytes_value
const void *alsa_get_elem_bytes(struct alsa_elem *elem, size_t *size) {
  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated) {
    if (size)
      *size = elem->count;
    return elem->bytes_value;
  }

  // for real elements, read from ALSA and cache in elem->bytes_value
  snd_ctl_elem_value_t *elem_value;

  snd_ctl_elem_value_alloca(&elem_value);
  snd_ctl_elem_value_set_numid(elem_value, elem->numid);
  snd_ctl_elem_read(elem->card->handle, elem_value);

  const void *data = snd_ctl_elem_value_get_bytes(elem_value);

  // cache the data in elem->bytes_value (free old value first)
  if (elem->bytes_value)
    free(elem->bytes_value);
  elem->bytes_value = malloc(elem->count);
  memcpy(elem->bytes_value, data, elem->count);

  if (size)
    *size = elem->count;

  return elem->bytes_value;
}

// set the bytes data for a BYTES element
// for simulated elements, stores in elem->bytes_value and triggers callbacks
// for real elements, writes to ALSA
void alsa_set_elem_bytes(struct alsa_elem *elem, const void *data, size_t size) {
  if (elem->card->num == SIMULATED_CARD_NUM || elem->is_simulated) {
    // truncate to max capacity
    if (size > elem->bytes_size)
      size = elem->bytes_size;

    // skip if not changed
    if (elem->count == size &&
        memcmp(elem->bytes_value, data, size) == 0)
      return;

    memcpy(elem->bytes_value, data, size);
    elem->count = size;  // update actual length

    // schedule callback from idle to avoid GTK warnings
    if (!elem->pending_idle)
      elem->pending_idle = g_idle_add(alsa_elem_change_idle, elem);
    return;
  }

  snd_ctl_elem_value_t *elem_value;

  snd_ctl_elem_value_alloca(&elem_value);
  snd_ctl_elem_value_set_numid(elem_value, elem->numid);
  snd_ctl_elem_set_bytes(elem_value, (void *)data, size);
  snd_ctl_elem_write(elem->card->handle, elem_value);
}

// create a simulated optional element and add it to the card's element array
// used for optional controls that may not exist on all devices
struct alsa_elem *alsa_create_optional_elem(
  struct alsa_card *card,
  const char       *name,
  int               type,
  size_t            max_size
) {
  // allocate new element
  struct alsa_elem *elem = calloc(1, sizeof(struct alsa_elem));

  elem->card = card;
  elem->numid = 0;  // simulated elements have no numid
  elem->name = strdup(name);
  elem->type = type;
  elem->count = 1;
  elem->index = 0;

  // mark as simulated
  elem->is_simulated = 1;
  elem->is_writable = 1;
  elem->is_volatile = 0;

  // for BYTES elements, allocate buffer at max size
  if (type == SND_CTL_ELEM_TYPE_BYTES) {
    elem->bytes_value = malloc(max_size);
    elem->count = 0;  // actual length, starts at 0
    elem->bytes_size = max_size;  // max capacity
  }

  // add to card->elems array
  g_ptr_array_add(card->elems, elem);

  return elem;
}

// create a simulated optional enumerated element with item names
struct alsa_elem *alsa_create_optional_enum_elem(
  struct alsa_card *card,
  const char       *name,
  const char      **item_names,
  int               item_count
) {
  // check if element already exists
  struct alsa_elem *elem = get_elem_by_name(card->elems, name);
  if (elem)
    return elem;

  // allocate new element
  elem = calloc(1, sizeof(struct alsa_elem));

  elem->card = card;
  elem->numid = 0;  // simulated elements have no numid
  elem->name = strdup(name);
  elem->type = SND_CTL_ELEM_TYPE_ENUMERATED;
  elem->count = 1;
  elem->index = 0;

  // mark as simulated
  elem->is_simulated = 1;
  elem->is_writable = 1;
  elem->is_volatile = 0;

  // set up enum items
  elem->item_count = item_count;
  elem->item_names = calloc(item_count, sizeof(char *));
  for (int i = 0; i < item_count; i++)
    elem->item_names[i] = strdup(item_names[i]);

  elem->min_val = 0;
  elem->max_val = item_count - 1;
  elem->value = 0;

  // add to card->elems array
  g_ptr_array_add(card->elems, elem);

  return elem;
}

//
// create/destroy alsa cards
//

static void alsa_get_elem_tlv(struct alsa_elem *elem) {
  struct alsa_card *card = elem->card;

  if (elem->type != SND_CTL_ELEM_TYPE_INTEGER)
    return;

  snd_ctl_elem_info_t *elem_info;

  snd_ctl_elem_info_alloca(&elem_info);
  snd_ctl_elem_info_set_numid(elem_info, elem->numid);
  snd_ctl_elem_info(card->handle, elem_info);

  if (!snd_ctl_elem_info_is_tlv_readable(elem_info))
    return;

  snd_ctl_elem_id_t *elem_id;
  unsigned int tlv[MAX_TLV_RANGE_SIZE];
  unsigned int *dbrec;
  int ret;
  long min_cdB, max_cdB;

  snd_ctl_elem_id_alloca(&elem_id);
  snd_ctl_elem_id_set_numid(elem_id, elem->numid);

  ret = snd_ctl_elem_tlv_read(
    card->handle, elem_id, tlv, sizeof(tlv)
  );
  if (ret < 0) {
    fprintf(stderr, "TLV read error: %s\n", snd_strerror(ret));
    return;
  }

  // meter map
  if (tlv[SNDRV_CTL_TLVO_TYPE] == SNDRV_CTL_TLVT_FCP_CHANNEL_LABELS) {
    int label_data_size = tlv[SNDRV_CTL_TLVO_LEN];
    char *label_data = (char *)&tlv[SNDRV_CTL_TLVO_LEN + 1];

    // check that there are at least elem->count labels in the data
    int label_count = 0;
    for (int i = 0; i < label_data_size; i++) {
      if (!label_data[i])
        label_count++;
    }

    if (label_count < elem->count) {
      fprintf(
        stderr,
        "TLV label count %d < %d\n",
        label_count,
        elem->count
      );
      return;
    }

    if (elem->count < 0 || elem->count > 255) {
      fprintf(stderr, "TLV label count %d out of range\n", elem->count);
      exit(1);
    }

    elem->meter_labels = calloc(elem->count, sizeof(char *));

    char *cur_label = label_data;
    for (int i = 0; i < elem->count; i++) {
      elem->meter_labels[i] = strdup(cur_label);
      if (!elem->meter_labels[i]) {
        fprintf(stderr, "strdup failed\n");
        exit(1);
      }

      cur_label += strlen(cur_label) + 1;
    }

  /* firmware version TLV contains socket location */
  } else if (tlv[SNDRV_CTL_TLVO_TYPE] == 0x53434B54) {
    card->fcp_socket = strdup((char *)&tlv[SNDRV_CTL_TLVO_LEN + 1]);

  /* dB range */
  } else {
    ret = snd_tlv_parse_dB_info(tlv, sizeof(tlv), &dbrec);
    if (ret <= 0) {
      fprintf(stderr, "TLV parse error: %s\n", snd_strerror(ret));
      return;
    }

    int min_val = snd_ctl_elem_info_get_min(elem_info);
    int max_val = snd_ctl_elem_info_get_max(elem_info);

    ret = snd_tlv_get_dB_range(
      dbrec, min_val, max_val, &min_cdB, &max_cdB
    );
    if (ret != 0) {
      fprintf(stderr, "TLV range error: %s\n", snd_strerror(ret));
      return;
    }

    elem->min_val = min_val;
    elem->max_val = max_val;
    elem->dB_type = dbrec[SNDRV_CTL_TLVO_TYPE];
    elem->min_cdB = min_cdB;
    elem->max_cdB = max_cdB;
  }
}

static void alsa_get_elem(struct alsa_card *card, int numid) {
  // allocate a temporary struct alsa_elem (will be copied later if
  // we want to keep it)
  struct alsa_elem alsa_elem = {};

  // keep a reference to the card in the element
  alsa_elem.card = card;

  // get the control's numeric identifier (different to the index
  // into this array)
  alsa_elem.numid = numid;

  // get the control's info
  alsa_elem.type = alsa_get_elem_type(&alsa_elem);
  alsa_elem.name = alsa_get_elem_name(&alsa_elem);
  alsa_elem.count = alsa_get_elem_count(&alsa_elem);
  alsa_elem.ctl_index = alsa_get_elem_ctl_index(&alsa_elem);

  switch (alsa_elem.type) {
    case SND_CTL_ELEM_TYPE_BOOLEAN:
    case SND_CTL_ELEM_TYPE_ENUMERATED:
    case SND_CTL_ELEM_TYPE_INTEGER:
    case SND_CTL_ELEM_TYPE_BYTES:
      break;
    default:
      return;
  }

  if (strstr(alsa_elem.name, "Validity"))
    return;
  if (strstr(alsa_elem.name, "Channel Map"))
    return;

  alsa_get_elem_tlv(&alsa_elem);

  // get integer range if not set by TLV
  if (alsa_elem.type == SND_CTL_ELEM_TYPE_INTEGER &&
      alsa_elem.min_val >= alsa_elem.max_val)
    alsa_get_elem_int_range(&alsa_elem);

  // Scarlett 1st Gen driver puts two volume controls/mutes in the
  // same element, so split them out to match the other series
  int count = alsa_elem.count;

  if (strcmp(alsa_elem.name, "Level Meter") == 0)
    count = 1;

  if (count > 2)
    count = 1;

  for (int i = 0; i < count; i++, alsa_elem.lr_num++) {
    alsa_elem.index = i;

    // allocate new element and copy data
    struct alsa_elem *elem = malloc(sizeof(struct alsa_elem));
    *elem = alsa_elem;

    // Initialise value cache for change detection
    if (elem->count == 1)
      elem->value = alsa_get_elem_value(elem);
    else if (elem->count > 1)
      elem->values = alsa_get_elem_int_values(elem);

    g_ptr_array_add(card->elems, elem);
  }
}

static int compare_ctl_index(const void *a, const void *b) {
  const struct alsa_elem *ea = *(struct alsa_elem * const *)a;
  const struct alsa_elem *eb = *(struct alsa_elem * const *)b;

  return ea->ctl_index - eb->ctl_index;
}

// A meter with more channels than one ALSA control holds (128) arrives
// as several "Level Meter" controls, ctl_index 0, 1, ..., each with the
// next run of channels and its own labels. Join them into the first so
// that the rest of the program sees one meter, as before: the counts and
// labels are concatenated, and alsa_get_elem_int_values() reads every
// part. Called once the element list is complete, before anything looks
// the meter up.
void alsa_join_level_meter_parts(struct alsa_card *card) {
  struct alsa_elem *parts[MAX_METER_PARTS];
  int n = 0;

  for (int i = 0; i < card->elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(card->elems, i);

    if (strcmp(elem->name, "Level Meter") != 0)
      continue;
    if (n == MAX_METER_PARTS) {
      fprintf(stderr, "more than %d Level Meter controls; ignoring the rest\n",
              MAX_METER_PARTS);
      break;
    }
    parts[n++] = elem;
  }
  if (n < 2)
    return;

  qsort(parts, n, sizeof(parts[0]), compare_ctl_index);

  struct alsa_elem *base = parts[0];
  int total = 0;
  int have_labels = 1;

  for (int p = 0; p < n; p++) {
    total += parts[p]->count;
    if (!parts[p]->meter_labels)
      have_labels = 0;
  }

  // labels: concatenate, or drop them all if any part lacks its own,
  // since a partial list would misname every later channel
  char **labels = NULL;
  if (have_labels) {
    labels = calloc(total, sizeof(char *));
    for (int p = 0, offset = 0; p < n; p++) {
      memcpy(labels + offset, parts[p]->meter_labels,
             parts[p]->count * sizeof(char *));
      offset += parts[p]->count;
      free(parts[p]->meter_labels);
      parts[p]->meter_labels = NULL;
    }
  } else {
    for (int p = 0; p < n; p++) {
      if (!parts[p]->meter_labels)
        continue;
      for (int j = 0; j < parts[p]->count; j++)
        free(parts[p]->meter_labels[j]);
      free(parts[p]->meter_labels);
      parts[p]->meter_labels = NULL;
    }
  }

  // simulated values, if every part has them; a real card re-reads below
  long *values = NULL;
  int have_values = 1;
  for (int p = 0; p < n; p++)
    if (!parts[p]->values)
      have_values = 0;
  if (have_values) {
    values = calloc(total, sizeof(long));
    for (int p = 0, offset = 0; p < n; p++) {
      memcpy(values + offset, parts[p]->values,
             parts[p]->count * sizeof(long));
      offset += parts[p]->count;
    }
  }

  for (int p = 0; p < n; p++) {
    base->meter_part_numid[p] = parts[p]->numid;
    base->meter_part_count[p] = parts[p]->count;
  }
  base->meter_n_parts = n;

  // retire the other parts; nothing holds a pointer to them yet
  for (int p = 1; p < n; p++) {
    g_ptr_array_remove(card->elems, parts[p]);
    free(parts[p]->name);
    free(parts[p]->values);
    free(parts[p]);
  }

  free(base->values);
  base->values = values;
  base->count = total;
  base->meter_labels = labels;

  if (!base->is_simulated && card->num != SIMULATED_CARD_NUM) {
    free(base->values);
    base->values = alsa_get_elem_int_values(base);
  }
}

// scan the ALSA ctl element list container and put the useful
// elements into the cards->elems array of struct alsa_elem
static void alsa_get_elem_list(struct alsa_card *card) {
  snd_ctl_elem_list_t *list;
  int count;

  // get the list from ALSA
  snd_ctl_elem_list_malloc(&list);
  snd_ctl_elem_list(card->handle, list);
  count = snd_ctl_elem_list_get_count(list);
  snd_ctl_elem_list_alloc_space(list, count);
  snd_ctl_elem_list(card->handle, list);

  // for each element in the list
  for (int i = 0; i < count; i++) {
    int numid = snd_ctl_elem_list_get_numid(list, i);
    alsa_get_elem(card, numid);
  }

  alsa_join_level_meter_parts(card);

  // free the ALSA list
  snd_ctl_elem_list_free_space(list);
  snd_ctl_elem_list_free(list);
}

static void alsa_set_elem_lr_num(struct alsa_elem *elem) {
  const char *name = elem->name;
  char side;

  if (strncmp(name, "Master Playback", 15) == 0 ||
      strncmp(name, "Master HW Playback", 18) == 0)
    elem->lr_num = 0;

  else if (strncmp(name, "Master", 6) == 0)
    if (sscanf(name, "Master %d%c", &elem->lr_num, &side) != 2)
      printf("can't parse Master '%s'\n", name);
    else
      elem->lr_num = elem->lr_num * 2
                     - (side == 'L' || side == ' ')
                     + elem->index;

  else
    elem->lr_num = get_num_from_string(name);
}

void alsa_set_lr_nums(struct alsa_card *card) {
  for (int i = 0; i < card->elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(card->elems, i);

    alsa_set_elem_lr_num(elem);
  }
}

static void get_routing_srcs(struct alsa_card *card) {
  struct alsa_elem *elem = card->sample_capture_elem;

  int count = alsa_get_item_count(elem);
  card->routing_srcs = g_array_new(
    FALSE, TRUE, sizeof(struct routing_src)
  );
  g_array_set_size(card->routing_srcs, count);

  for (int i = 0; i < count; i++) {
    char *name = alsa_get_item_name(elem, i);

    struct routing_src *r = &g_array_index(
      card->routing_srcs, struct routing_src, i
    );
    r->card = card;
    r->id = i;
    r->level_index = -1;

    if (strcmp(name, "Off") == 0)
      r->port_category = PC_OFF;
    else if (strncmp(name, "Mix", 3) == 0)
      r->port_category = PC_MIX;
    else if (strncmp(name, "DSP", 3) == 0)
      r->port_category = PC_DSP;
    else if (strncmp(name, "PCM", 3) == 0)
      r->port_category = PC_PCM;
    else {
      r->port_category = PC_HW;

      if (strncmp(name, "Analog", 6) == 0)
        r->hw_type = HW_TYPE_ANALOGUE;
      else if (strncmp(name, "S/PDIF", 6) == 0)
        r->hw_type = HW_TYPE_SPDIF;
      else if (strncmp(name, "SPDIF", 5) == 0)
        r->hw_type = HW_TYPE_SPDIF;
      else if (strncmp(name, "ADAT", 4) == 0)
        r->hw_type = HW_TYPE_ADAT;
      else if (strncmp(name, "Dante", 5) == 0)
        r->hw_type = HW_TYPE_DANTE;
    }

    r->name = name;
    r->lr_num =
      r->port_category == PC_MIX
        ? mix_label_to_num(name + 4, NULL) + 1
        : get_num_from_string(name);

    r->port_num = card->routing_in_count[r->port_category]++;
  }

  assert(card->routing_in_count[PC_MIX] <= MAX_MIX_OUT);
}

// return true if the element is an routing sink enum, e.g.:
// PCM xx Capture Enum
// Mixer Input xx Capture Enum
// Analogue Output xx Playback Enum
// S/PDIF Output xx Playback Enum
// ADAT Output xx Playback Enum
//
// or new style:
// PCM xx Capture Enum
// Mixer xx Capture Enum
// Analogue xx Playback Enum
// S/PDIF xx Playback Enum
// ADAT xx Playback Enum

static int is_elem_routing_snk(struct alsa_elem *elem) {
  if (strstr(elem->name, "Capture Route") ||
      strstr(elem->name, "Input Playback Route") ||
      (strncmp(elem->name, "Master ", 7) == 0 &&
       strstr(elem->name, "Source Playback Enu")))
    return 1;

  if (strstr(elem->name, "Capture Enum") && (
       strncmp(elem->name, "PCM ", 4) == 0 ||
       strncmp(elem->name, "Mixer ", 6) == 0 ||
       strncmp(elem->name, "DSP ", 4) == 0
     ))
    return 1;

  if (strstr(elem->name, "Playback Enum") && (
       strncmp(elem->name, "Analogue ", 9) == 0 ||
       strncmp(elem->name, "S/PDIF ", 7) == 0 ||
       strncmp(elem->name, "ADAT ", 5) == 0 ||
       strncmp(elem->name, "Dante ", 6) == 0
     ))
    return 1;

  return 0;
}

static void get_routing_snks(struct alsa_card *card) {
  GPtrArray *elems = card->elems;

  int count = 0;
  struct alsa_elem *first_mix_snk = NULL;

  // count and label routing snks
  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->card)
      continue;

    if (!is_elem_routing_snk(elem))
      continue;

    elem->is_routing_snk = 1;

    if (strncmp(elem->name, "Mixer", 5) == 0 ||
        strncmp(elem->name, "Matrix", 6) == 0) {
      elem->port_category = PC_MIX;

      if (!first_mix_snk)
        first_mix_snk = elem;

    } else if (strncmp(elem->name, "DSP", 3) == 0) {
      elem->port_category = PC_DSP;
    } else if (strncmp(elem->name, "PCM", 3) == 0 ||
               strncmp(elem->name, "Input Source", 12) == 0) {
      elem->port_category = PC_PCM;
    } else if (strstr(elem->name, "Playback Enu")) {
      elem->port_category = PC_HW;

      if (strncmp(elem->name, "Analog", 6) == 0)
        elem->hw_type = HW_TYPE_ANALOGUE;
      else if (strncmp(elem->name, "S/PDIF", 6) == 0 ||
               strstr(elem->name, "SPDIF"))
        elem->hw_type = HW_TYPE_SPDIF;
      else if (strstr(elem->name, "ADAT"))
        elem->hw_type = HW_TYPE_ADAT;
      else if (strncmp(elem->name, "Dante", 5) == 0)
        elem->hw_type = HW_TYPE_DANTE;
    } else {
      printf("unknown mixer routing elem %s\n", elem->name);
      continue;
    }

    if (elem->lr_num <= 0) {
      fprintf(stderr, "routing sink %s had no number\n", elem->name);
      continue;
    }

    count++;
  }

  // Check mixer input capabilities from first PC_MIX sink
  if (first_mix_snk) {
    if (!alsa_get_elem_writable(first_mix_snk))
      card->has_fixed_mixer_inputs = 1;

    int item_count = alsa_get_item_count(first_mix_snk);
    for (int i = 0; i < item_count; i++) {
      char *item_name = alsa_get_item_name(first_mix_snk, i);
      if (strncmp(item_name, "Mix", 3) == 0) {
        card->mixer_has_mix_srcs = 1;
        break;
      }
    }
  }

  // create an array of routing snks pointing to those elements
  card->routing_snks = g_array_new(
    FALSE, TRUE, sizeof(struct routing_snk)
  );
  g_array_set_size(card->routing_snks, count);

  // count through card->routing_snks
  int j = 0;

  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->is_routing_snk)
      continue;

    struct routing_snk *r = &g_array_index(
      card->routing_snks, struct routing_snk, j
    );
    r->idx = j;
    r->level_index = -1;
    j++;
    r->elem = elem;
    elem->port_num = card->routing_out_count[elem->port_category]++;

    // Cache monitor group element pointers for HW analogue outputs
    if (elem->port_category == PC_HW && elem->hw_type == HW_TYPE_ANALOGUE) {
      char ctrl_name[64];

      snprintf(ctrl_name, sizeof(ctrl_name),
               "Main Group Output %d Playback Switch", elem->lr_num);
      r->main_group_switch = get_elem_by_name(card->elems, ctrl_name);

      snprintf(ctrl_name, sizeof(ctrl_name),
               "Alt Group Output %d Playback Switch", elem->lr_num);
      r->alt_group_switch = get_elem_by_name(card->elems, ctrl_name);

      snprintf(ctrl_name, sizeof(ctrl_name),
               "Main Group Output %d Source Playback Enum", elem->lr_num);
      r->main_group_source = get_elem_by_name(card->elems, ctrl_name);

      snprintf(ctrl_name, sizeof(ctrl_name),
               "Alt Group Output %d Source Playback Enum", elem->lr_num);
      r->alt_group_source = get_elem_by_name(card->elems, ctrl_name);

      snprintf(ctrl_name, sizeof(ctrl_name),
               "Main Group Output %d Trim Playback Volume", elem->lr_num);
      r->main_group_trim = get_elem_by_name(card->elems, ctrl_name);

      snprintf(ctrl_name, sizeof(ctrl_name),
               "Alt Group Output %d Trim Playback Volume", elem->lr_num);
      r->alt_group_trim = get_elem_by_name(card->elems, ctrl_name);

      // Initialize effective_source_idx to normal routing value
      r->effective_source_idx = alsa_get_elem_value(elem);
    } else {
      // Non-HW-analogue sinks just use normal routing
      r->effective_source_idx = alsa_get_elem_value(elem);
    }

    // Cache is_left status
    // For fixed mixer inputs, use source's left/right (lr_num can be
    // misaligned on devices with odd analogue input count)
    if (elem->port_category == PC_MIX && !alsa_get_elem_writable(elem)) {
      int src_id = r->effective_source_idx;
      if (src_id > 0 && src_id < card->routing_srcs->len) {
        struct routing_src *src = &g_array_index(
          card->routing_srcs, struct routing_src, src_id
        );
        r->is_left = (src->lr_num % 2) == 1;
      } else {
        r->is_left = (elem->lr_num % 2) == 1;
      }
    } else {
      r->is_left = (elem->lr_num % 2) == 1;
    }
  }

  assert(j == count);
  assert(card->routing_out_count[PC_MIX] <= MAX_MUX_IN);
}

// Build lookup table mapping monitor group source enum values to routing
// source indices. The monitor group source enums (Main/Alt Group Output X
// Source Playback Enum) have different indices than the main routing
// sources, so we need this mapping.
static void get_monitor_group_src_map(struct alsa_card *card) {
  // Find any monitor group source enum to get the item names
  struct alsa_elem *vg_elem = get_elem_by_name(
    card->elems, "Main Group Output 1 Source Playback Enum"
  );
  if (!vg_elem) {
    card->monitor_group_src_map = NULL;
    card->monitor_group_src_map_count = 0;
    return;
  }

  int count = alsa_get_item_count(vg_elem);
  card->monitor_group_src_map = g_malloc(count * sizeof(int));
  card->monitor_group_src_map_count = count;

  // For each monitor group enum item, find matching routing source by name
  for (int i = 0; i < count; i++) {
    char *vg_name = alsa_get_item_name(vg_elem, i);
    card->monitor_group_src_map[i] = 0;  // Default to "Off"

    for (int j = 0; j < card->routing_srcs->len; j++) {
      struct routing_src *r_src = &g_array_index(
        card->routing_srcs, struct routing_src, j
      );
      if (strcmp(vg_name, r_src->name) == 0) {
        card->monitor_group_src_map[i] = j;
        break;
      }
    }
  }
}

void alsa_get_routing_controls(struct alsa_card *card) {

  // check that we can find a routing control
  card->sample_capture_elem =
    get_elem_by_name(card->elems, "PCM 01 Capture Enum");
  if (!card->sample_capture_elem)
    card->sample_capture_elem =
      get_elem_by_name(card->elems, "PCM 1 Capture Enum");
  if (!card->sample_capture_elem)
    card->sample_capture_elem =
      get_elem_by_name(card->elems, "Input Source 01 Capture Route");

  if (!card->sample_capture_elem) {
    fprintf(
      stderr,
      "can't find routing control PCM 01 Capture Enum or "
      "Input Source 01 Capture Route\n"
    );

    return;
  }

  get_routing_srcs(card);
  get_routing_snks(card);
  get_monitor_group_src_map(card);

  // look up Digital I/O Mode element for HW I/O availability
  card->digital_io_mode_elem =
    get_elem_by_prefix(card->elems, "Digital I/O Mode");
  if (!card->digital_io_mode_elem)
    card->digital_io_mode_elem =
      get_elem_by_prefix(card->elems, "S/PDIF Mode");
  if (!card->digital_io_mode_elem) {
    card->digital_io_mode_elem =
      get_elem_by_prefix(card->elems, "S/PDIF Source");
    card->digital_io_mode_live = 1;
  }

  // cache the mode value at init time
  if (card->digital_io_mode_elem)
    card->digital_io_mode = alsa_get_elem_value(card->digital_io_mode_elem);

  // initialize HW I/O limits (sample rate unknown at this point, so
  // limits will be set to -1 meaning all available)
  update_hw_io_limits(card);
}

void alsa_elem_change(struct alsa_elem *elem) {
  if (!elem || !elem->callbacks)
    return;

  for (GList *l = elem->callbacks; l; l = l->next) {
    struct alsa_elem_callback *cb = (struct alsa_elem_callback *)l->data;

    if (!cb || !cb->callback)
      continue;

    cb->callback(elem, cb->data);
  }
}

static void card_destroy_callback(void *data) {
  struct alsa_card *card = data;

  // cancel the levels timer first to prevent it firing with freed data
  if (card->levels_timer) {
    g_source_remove(card->levels_timer);
    card->levels_timer = 0;
  }

  // close the windows associated with this card
  destroy_card_window(card);

  // free all elements and their callbacks
  if (card->elems) {
    for (int i = 0; i < card->elems->len; i++) {
      struct alsa_elem *elem = g_ptr_array_index(card->elems, i);

      // free callback list
      for (GList *l = elem->callbacks; l; l = l->next) {
        struct alsa_elem_callback *cb = l->data;

        // call cleanup function if provided
        if (cb->destroy && cb->data)
          cb->destroy(cb->data);

        free(cb);
      }
      g_list_free(elem->callbacks);

      // cancel pending idle callback
      if (elem->pending_idle)
        g_source_remove(elem->pending_idle);

      // free element data
      if (elem->name)
        free(elem->name);
      if (elem->values)
        free(elem->values);
      if (elem->bytes_value)
        free(elem->bytes_value);
      if (elem->meter_labels) {
        for (int j = 0; j < elem->count; j++)
          free(elem->meter_labels[j]);
        free(elem->meter_labels);
      }
      if (elem->item_names) {
        for (int j = 0; j < elem->item_count; j++)
          free(elem->item_names[j]);
        free(elem->item_names);
      }

      // free the element struct itself
      free(elem);
    }
    g_ptr_array_free(card->elems, TRUE);
  }

  // free routing arrays
  if (card->routing_srcs) {
    for (int i = 0; i < card->routing_srcs->len; i++) {
      struct routing_src *src = &g_array_index(
        card->routing_srcs, struct routing_src, i
      );
      g_free(src->display_name);
    }
    g_array_free(card->routing_srcs, TRUE);
  }
  if (card->routing_snks) {
    for (int i = 0; i < card->routing_snks->len; i++) {
      struct routing_snk *snk = &g_array_index(
        card->routing_snks, struct routing_snk, i
      );
      g_free(snk->display_name);
    }
    g_array_free(card->routing_snks, TRUE);
  }
  g_free(card->monitor_group_src_map);

  // close ALSA handle
  if (card->handle)
    snd_ctl_close(card->handle);

  // unref IO channel
  if (card->io_channel)
    g_io_channel_unref(card->io_channel);

  free(card->device);
  free(card->serial);
  free(card->name);
  free(card->fcp_socket);
  free(card);

  // go through the alsa_cards array and clear the entry for this card
  for (int i = 0; i < alsa_cards->len; i++) {
    struct alsa_card **card_ptr =
      &g_array_index(alsa_cards, struct alsa_card *, i);
    if (*card_ptr == card)
      *card_ptr = NULL;
  }
}

void alsa_init_mixer_gains_cache(struct alsa_card *card) {
  GPtrArray *elems = card->elems;

  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->card)
      continue;

    if (!strstr(elem->name, "Playback Volume"))
      continue;

    // Gen 2+: "Mix X Input Y", Gen 1: "Matrix Y Mix X"
    if (strncmp(elem->name, "Mix ", 4) &&
        strncmp(elem->name, "Matrix ", 7))
      continue;

    char *mix_str = strstr(elem->name, "Mix ");
    if (!mix_str || !mix_str[4])
      continue;

    int mix_num = mix_label_to_num(mix_str + 4, NULL);
    int input_num = get_num_from_string(elem->name) - 1;

    if (mix_num < 0 || mix_num >= MAX_MIX_OUT)
      continue;
    if (input_num < 0 || input_num >= MAX_MUX_IN)
      continue;

    card->mixer_gains[mix_num][input_num] = elem;
  }
}

// Complete card initialisation after the driver is ready
static void complete_card_init(struct alsa_card *card) {

  // Get full element list and create main window
  alsa_get_elem_list(card);
  alsa_set_lr_nums(card);
  alsa_get_routing_controls(card);
  alsa_init_mixer_gains_cache(card);
  optional_controls_init(card);
  custom_names_init(card);
  port_enable_init(card);
  stereo_link_init(card);
  dsp_state_init(card);
  card->best_firmware_version = scarlett2_get_best_firmware_version(card->pid);

  // For FCP/scarlett4 devices, get the 4-valued best firmware version
  // and read the current device firmware versions
  if (card->driver_type == DRIVER_TYPE_SOCKET) {
    card->best_firmware_version_4 = scarlett4_get_best_firmware_version(card->pid);

    // Read current device firmware version
    struct alsa_elem *fw_elem = get_elem_by_name(card->elems, "Firmware Version");
    if (fw_elem && fw_elem->count == 4) {
      long *values = alsa_get_elem_int_values(fw_elem);
      if (values) {
        for (int i = 0; i < 4; i++)
          card->firmware_version_4[i] = values[i];
        g_free(values);
      }
    }

    // Read current device ESP firmware version
    struct alsa_elem *esp_elem = get_elem_by_name(card->elems, "ESP Firmware Version");
    if (esp_elem && esp_elem->count == 4) {
      long *values = alsa_get_elem_int_values(esp_elem);
      if (values) {
        for (int i = 0; i < 4; i++)
          card->esp_firmware_version[i] = values[i];
        g_free(values);
      }
    }
  }

  if (card->serial) {
    // Call the reopen callbacks for this card
    struct reopen_callback *rc = g_hash_table_lookup(
      reopen_callbacks, card->serial
    );
    if (rc)
      rc->callback(rc->data);

    g_hash_table_remove(reopen_callbacks, card->serial);
  }

  // Save initial configuration on first-ever load
  save_initial_config(card);

  create_card_window(card);
}

// Check if the Firmware Version control has a TLV and is locked,
// indicating the driver is ready
static int check_driver_ready(snd_ctl_elem_info_t *info) {
  return snd_ctl_elem_info_is_tlv_readable(info) &&
         snd_ctl_elem_info_is_locked(info);
}

// Check if the FCP driver is initialised
static void check_driver_init(
  struct alsa_card *card, int numid, unsigned int mask
) {

  // Ignore controls going away
  if (mask == SND_CTL_EVENT_MASK_REMOVE)
    return;

  // Get the control's info
  snd_ctl_elem_id_t *id;
  snd_ctl_elem_info_t *info;

  snd_ctl_elem_id_alloca(&id);
  snd_ctl_elem_info_alloca(&info);

  snd_ctl_elem_id_set_numid(id, numid);
  snd_ctl_elem_info_set_id(info, id);

  if (snd_ctl_elem_info(card->handle, info) < 0) {
    fprintf(stderr, "error getting elem info %d\n", numid);
    return;
  }

  const char *name = snd_ctl_elem_info_get_name(info);

  // Check if it's the Firmware Version control being updated
  if (strcmp(name, "Firmware Version"))
    return;

  // Check if the driver is ready
  if (!check_driver_ready(info))
    return;

  // The driver is initialised; update the card's driver type
  card->driver_type = DRIVER_TYPE_SOCKET;

  // Complete the card initialisation
  complete_card_init(card);
}

static gboolean alsa_card_callback(
  GIOChannel    *source,
  GIOCondition   condition,
  void          *data
) {
  struct alsa_card *card = data;
  snd_ctl_event_t *event;

  snd_ctl_event_alloca(&event);
  if (!card->handle) {
    printf("oops, no card handle??\n");
    return 0;
  }
  int err = snd_ctl_read(card->handle, event);
  if (err == 0) {
    printf("alsa_card_callback nothing to read??\n");
    return 0;
  }
  if (err < 0) {
    if (err == -ENODEV)
      return 0;
    printf("card_callback_error %d\n", err);
    exit(1);
  }

  if (snd_ctl_event_get_type(event) != SND_CTL_EVENT_ELEM)
    return 1;

  int numid = snd_ctl_event_elem_get_numid(event);
  unsigned int mask = snd_ctl_event_elem_get_mask(event);

  // Check if we're waiting for FCP driver to initialise and check if
  // it's now ready
  if (card->driver_type == DRIVER_TYPE_SOCKET_UNINIT) {
    check_driver_init(card, numid, mask);
    return 1;
  }

  if (mask == SND_CTL_EVENT_MASK_REMOVE) {
    card_destroy_callback(card);
    return 0;
  }

  if (!(mask & (SND_CTL_EVENT_MASK_VALUE | SND_CTL_EVENT_MASK_INFO)))
    return 1;

  for (int i = 0; i < card->elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(card->elems, i);

    if (elem->numid == numid) {
      // Update cached value
      int value_changed = 0;

      if (elem->count == 1) {
        long new_value = alsa_get_elem_value(elem);
        value_changed = new_value != elem->value;
        elem->value = new_value;
      } else if (elem->count > 1) {
        long *new_values = alsa_get_elem_int_values(elem);
        value_changed = !elem->values ||
          memcmp(new_values, elem->values, elem->count * sizeof(long)) != 0;
        free(elem->values);
        elem->values = new_values;
      }

      // Info events (writable/range changes) always need a
      // callback; value-only events only when the value changed.
      if (value_changed || (mask & SND_CTL_EVENT_MASK_INFO))
        alsa_elem_change(elem);
    }
  }

  return 1;
}

// go through the alsa_cards array and look for an entry with the
// matching card_num
static struct alsa_card *find_card_by_card_num(int card_num) {
  for (int i = 0; i < alsa_cards->len; i++) {
    struct alsa_card **card_ptr =
      &g_array_index(alsa_cards, struct alsa_card *, i);
    if (!*card_ptr)
      continue;
    if ((*card_ptr)->num == card_num)
      return *card_ptr;
  }

  return NULL;
}

// create a new entry in the alsa_cards array (either an unused entry
// or add a new entry to the end)
struct alsa_card *card_create(int card_num) {
  int i, found = 0;
  struct alsa_card **card_ptr;

  // look for an unused entry
  for (i = 0; i < alsa_cards->len; i++) {
    card_ptr = &g_array_index(alsa_cards, struct alsa_card *, i);
    if (!*card_ptr) {
      found = 1;
      break;
    }
  }

  // no unused entry? extend the array
  if (!found) {
    g_array_set_size(alsa_cards, i + 1);
    card_ptr = &g_array_index(alsa_cards, struct alsa_card *, i);
  }

  *card_ptr = calloc(1, sizeof(struct alsa_card));
  struct alsa_card *card = *card_ptr;
  card->num = card_num;
  card->elems = g_ptr_array_new();

  return card;
}

static void alsa_add_card_callback(struct alsa_card *card) {
  card->io_channel = g_io_channel_unix_new(card->pfd.fd);
  card->event_source_id = g_io_add_watch_full(
    card->io_channel, 0,
    G_IO_IN | G_IO_ERR | G_IO_HUP,
    alsa_card_callback, card, card_destroy_callback
  );
}

static void alsa_subscribe(struct alsa_card *card) {
  int count = snd_ctl_poll_descriptors_count(card->handle);

  if (count != 1) {
    printf("poll descriptors %d != 1", count);
    exit(1);
  }
  snd_ctl_subscribe_events(card->handle, 1);
  snd_ctl_poll_descriptors(card->handle, &card->pfd, 1);
}

// The value of the first token in the card's components string that
// starts with prefix, malloc'd, or NULL. snd-usb-audio publishes
// "USB<vid>:<pid>" there; snd-clarett (Thunderbolt Clarett and Red)
// publishes "Clarett:<slug>" and "FCP<family>:<model>".
static char *alsa_get_component(struct alsa_card *card, const char *prefix) {
  size_t plen = strlen(prefix);
  snd_ctl_card_info_t *info;

  snd_ctl_card_info_alloca(&info);
  if (snd_ctl_card_info(card->handle, info) < 0)
    return NULL;

  // space-separated list of components; find the one with our prefix
  const char *p = snd_ctl_card_info_get_components(info);

  while (*p) {
    size_t len = strcspn(p, " ");

    if (len > plen && strncmp(p, prefix, plen) == 0)
      return strndup(p + plen, len - plen);

    p += len;
    p += strspn(p, " ");
  }

  return NULL;
}

// Whether the card is driven by snd-clarett (driver name "Clarett")
static int alsa_is_snd_clarett(struct alsa_card *card) {
  snd_ctl_card_info_t *info;

  snd_ctl_card_info_alloca(&info);
  if (snd_ctl_card_info(card->handle, info) < 0)
    return 0;
  return strcmp(snd_ctl_card_info_get_driver(info), "Clarett") == 0;
}

// Read one whitespace-free word from a sysfs file into a malloc'd
// string, or return NULL.
static char *read_sysfs_word(const char *path) {
  char word[40];
  FILE *f = fopen(path, "r");

  if (!f)
    return NULL;

  int result = fscanf(f, "%39s", word);
  fclose(f);

  return result == 1 ? strdup(word) : NULL;
}

// The saved-state key of a snd-clarett card. The driver exposes the
// unit's serial number as its PCI device's "serial" file, so a unit
// keeps its own state, as a USB device does. Without it (an older
// driver, or the flash read failed) the key falls back to the model:
// its FCP model ID ("fcp-0002-0006"), else the driver's model slug.
// State saved under the slug, which older versions keyed every unit of
// a model on, is adopted the first time a unit is seen under its own
// key.
static void alsa_get_clarett_key(struct alsa_card *card) {
  char path[128];
  char *slug = alsa_get_component(card, "Clarett:");
  char *fcp_id = alsa_get_component(card, "FCP");
  unsigned int family, model;

  card->is_snd_clarett = 1;

  snprintf(
    path, sizeof(path),
    "/sys/class/sound/controlC%d/device/device/serial",
    card->num
  );
  card->serial = read_sysfs_word(path);

  if (card->serial) {
    card->serial_is_model_only = 0;
  } else if (fcp_id && sscanf(fcp_id, "%4x:%4x", &family, &model) == 2) {
    card->serial = g_strdup_printf("fcp-%04x-%04x", family, model);
    card->serial_is_model_only = 1;
  } else if (slug) {
    card->serial = strdup(slug);
    card->serial_is_model_only = 1;
  }

  if (fcp_id && sscanf(fcp_id, "%4x:%4x", &family, &model) == 2) {
    card->fcp_family = family;
    card->fcp_model = model;
  }

  if (card->serial && slug && strcmp(card->serial, slug) != 0)
    optional_state_adopt(slug, card->serial);

  free(slug);
  free(fcp_id);
}

static void alsa_get_usbid(struct alsa_card *card) {
  char path[256];
  snprintf(path, 256, "/proc/asound/card%d/usbid", card->num);

  FILE *f = fopen(path, "r");
  if (!f) {
    // Not a USB card (the Thunderbolt Clarett is PCIe); leave pid 0.
    // Everything keyed on the USB PID (port names, firmware images)
    // simply doesn't match, which is the intended fallback.
    if (errno != ENOENT)
      fprintf(stderr, "can't open %s: %s\n", path, strerror(errno));
    return;
  }

  int vid, pid;
  int result = fscanf(f, "%04x:%04x", &vid, &pid);
  fclose(f);

  if (result != 2) {
    fprintf(stderr, "can't read %s\n", path);
    return;
  }

  if (vid != 0x1235) {
    fprintf(stderr, "VID %04x != expected 0x1235 for Focusrite\n", vid);
    return;
  }

  card->pid = pid;
}

int alsa_card_is_red(struct alsa_card *card) {
  if (card->fcp_family)
    return card->fcp_family == FCP_FAMILY_RED;
  return card->name && strncmp(card->name, "Red ", 4) == 0;
}

// Read the USB serial number via sysfs.
// controlC<N>/device points to the ALSA sound card, whose own
// device symlink points to the USB interface; the parent of
// that is the USB device which has the serial file.
//
// card->serial is the key for per-device saved state (presets, custom
// names, window layout). A snd-clarett card is a PCI device and has its
// own key (alsa_get_clarett_key()).
static void alsa_get_serial_number(struct alsa_card *card) {
  char path[128];

  if (alsa_is_snd_clarett(card)) {
    alsa_get_clarett_key(card);
    return;
  }

  snprintf(
    path, sizeof(path),
    "/sys/class/sound/controlC%d/device/device/../serial",
    card->num
  );

  card->serial = read_sysfs_word(path);
  if (!card->serial)
    fprintf(stderr, "can't read %s: %s\n", path, strerror(errno));
}

// return true if the Firmware Version control exists and is writable
// and locked (i.e. the FCP server is running)
static int check_firmware_version_locked(struct alsa_card *card) {
  snd_ctl_elem_id_t   *id;
  snd_ctl_elem_info_t *info;

  snd_ctl_elem_id_alloca(&id);
  snd_ctl_elem_info_alloca(&info);

  // look for the Firmware Version control
  snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_CARD);
  snd_ctl_elem_id_set_name(id, "Firmware Version");
  snd_ctl_elem_info_set_id(info, id);

  // no Firmware Version control found
  int err = snd_ctl_elem_info(card->handle, info);
  if (err < 0)
    return 0;

  return check_driver_ready(info);
}

// return the driver type for this card
// DRIVER_TYPE_NONE: no driver
// DRIVER_TYPE_HWDEP: Scarlett2 driver
// DRIVER_TYPE_SOCKET: FCP driver
// DRIVER_TYPE_SOCKET_UNINIT: FCP driver, but not initialised
static int get_driver_type(struct alsa_card *card) {
  snd_hwdep_t *hwdep;

  int err = scarlett2_open_card(card->device, &hwdep);

  // no hwdep for this card - driver type none
  if (err == -ENOENT)
    return DRIVER_TYPE_NONE;

  // if we get EPERM, it's FCP but no server running
  if (err == -EPERM)
    return DRIVER_TYPE_SOCKET_UNINIT;

  // if we get EBUSY, it's FCP
  if (err == -EBUSY)
    // fcp-server locks the Firmware Version control when it has
    // finished starting up
    return check_firmware_version_locked(card) ?
      DRIVER_TYPE_SOCKET : DRIVER_TYPE_SOCKET_UNINIT;

  // failed to open hwdep
  if (err < 0)
    return DRIVER_TYPE_NONE;

  // we can open hwdep, so now check the protocol version
  int ver = scarlett2_get_protocol_version(hwdep);
  scarlett2_close(hwdep);

  // failed to get protocol version
  if (ver < 0)
    return DRIVER_TYPE_NONE;

  // hwdep protocol version 1.x.x is Scarlett2 driver
  if (SCARLETT2_HWDEP_VERSION_MAJOR(ver) == MAJOR_HWDEP_VERSION_SCARLETT2)
    return DRIVER_TYPE_HWDEP;

  // hwdep protocol version 2.x.x is FCP driver (but not initialised,
  // because we were able to open the hwdep)
  if (SCARLETT2_HWDEP_VERSION_MAJOR(ver) == MAJOR_HWDEP_VERSION_FCP)
    return DRIVER_TYPE_SOCKET_UNINIT;

  return DRIVER_TYPE_NONE;
}

static void card_init(struct alsa_card *card) {
  alsa_get_usbid(card);
  alsa_get_serial_number(card);
  alsa_subscribe(card);
  alsa_add_card_callback(card);

  card->driver_type = get_driver_type(card);

  // Driver not ready? Create the iface-waiting window
  if (card->driver_type == DRIVER_TYPE_SOCKET_UNINIT) {
    create_card_window(card);
    return;
  }

  complete_card_init(card);
}

// Is this a card we know how to talk to?
//
// USB devices are named after their USB product string ("Scarlett 4th
// Gen 16i16", "Clarett+ 2Pre", "Vocaster Two"), so a name prefix is
// enough for them. Non-USB Focusrite interfaces are named by their own
// driver and need not follow that convention: snd-clarett names its
// cards by model ("Clarett 2Pre", but also "Red 8Line"), so match the
// ALSA driver name as well. device-port-names.c keys the Thunderbolt
// Claretts' port names on those card names.
static int is_supported_card(snd_ctl_card_info_t *info) {
  const char *name = snd_ctl_card_info_get_name(info);
  const char *driver = snd_ctl_card_info_get_driver(info);

  if (strncmp(name, "Scarlett", 8) == 0 ||
      strncmp(name, "Clarett", 7) == 0 ||
      strncmp(name, "Vocaster", 8) == 0)
    return 1;

  // snd-clarett (Clarett 2Pre/4Pre/8Pre/8PreX, Red 4Pre/8Pre/8Line/16Line):
  // driver name "Clarett"
  if (strcmp(driver, "Clarett") == 0)
    return 1;

  return 0;
}

static void alsa_scan_cards(void) {
  snd_ctl_card_info_t *info;
  snd_ctl_t           *ctl;
  int                  card_num = -1;
  char                 device[32];
  struct alsa_card    *card;

  snd_ctl_card_info_alloca(&info);
  while (1) {
    int err = snd_card_next(&card_num);
    if (err < 0)
      fatal_alsa_error("snd_card_next", err);
    if (card_num < 0)
      break;

    snprintf(device, 32, "hw:%d", card_num);

    err = snd_ctl_open(&ctl, device, 0);
    if (err < 0)
      goto next;
    err = snd_ctl_card_info(ctl, info);
    if (err < 0)
      goto next;

    if (!is_supported_card(info))
      goto next;

    // is there already an entry for this card in alsa_cards?
    card = find_card_by_card_num(card_num);

    // yes: skip
    if (card)
      goto next;

    // no: create
    card = card_create(card_num);

    card->device = strdup(device);
    card->name = strdup(snd_ctl_card_info_get_name(info));
    card->handle = ctl;

    card_init(card);

    continue;

  next:
    snd_ctl_close(ctl);
  }
}

// inotify

static gboolean inotify_callback(
  GIOChannel    *source,
  GIOCondition  condition,
  void          *data
) {
  char buf[4096] __attribute__ ((aligned(__alignof__(struct inotify_event))));
  const struct inotify_event *event;
  int len;

  len = read(inotify_fd, &buf, sizeof(buf));
  if (len < 0) {
    perror("inotify read");
    exit(1);
  }

  for (
    event = (struct inotify_event *)buf;
    (char *)event < buf + len;
    event = (struct inotify_event *)
              ((char *)event + sizeof(*event) + event->len)
  ) {
    if (event->mask & IN_CREATE &&
        len &&
        strncmp(event->name, "control", 7) == 0) {

      // can't rescan for new cards too fast
      sleep(1);
      alsa_scan_cards();
    }
  }

  return TRUE;
}

static void alsa_inotify_init(void) {
  GIOChannel *io_channel;

  inotify_fd = inotify_init();
  inotify_wd = inotify_add_watch(inotify_fd, "/dev/snd", IN_CREATE);
  io_channel = g_io_channel_unix_new(inotify_fd);
  g_io_add_watch_full(
    io_channel, 0,
    G_IO_IN | G_IO_ERR | G_IO_HUP,
    inotify_callback, NULL, NULL
  );
}

void alsa_init(void) {
  alsa_cards = g_array_new(FALSE, TRUE, sizeof(struct alsa_card *));
  reopen_callbacks = g_hash_table_new_full(
    g_str_hash, g_str_equal, g_free, g_free
  );
  alsa_inotify_init();
  alsa_scan_cards();
}

void alsa_register_reopen_callback(
  const char     *serial,
  ReOpenCallback *callback,
  void           *data
) {
  struct reopen_callback *rc = g_new0(struct reopen_callback, 1);
  rc->callback = callback;
  rc->data = data;

  g_hash_table_insert(reopen_callbacks, g_strdup(serial), rc);
}

void alsa_unregister_reopen_callback(const char *serial) {
  g_hash_table_remove(reopen_callbacks, serial);
}

int alsa_has_reopen_callbacks(void) {
  return g_hash_table_size(reopen_callbacks);
}
