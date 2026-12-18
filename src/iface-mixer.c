// SPDX-FileCopyrightText: 2022-2025 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include "custom-names.h"
#include "device-port-names.h"
#include "glow.h"
#include "gtkdial.h"
#include "gtkhelper.h"
#include "iface-mixer.h"
#include "presets.h"
#include "window-preferences.h"
#include "routing-lines.h"
#include "stringhelper.h"
#include "tooltips.h"
#include "widget-boolean.h"
#include "widget-drop-down.h"
#include "widget-dual.h"
#include "widget-gain.h"
#include "widget-input-select.h"
#include "widget-label.h"
#include "widget-sample-rate.h"
#include "window-configuration.h"
#include "window-dsp.h"
#include "window-helper.h"
#include "window-levels.h"
#include "window-mixer.h"
#include "window-routing.h"
#include "window-startup.h"

// find the routing sink for a hardware output by port number
static struct routing_snk *get_output_r_snk(
  struct alsa_card *card,
  int               port_num
) {
  for (int i = 0; i < card->routing_snks->len; i++) {
    struct routing_snk *r_snk = &g_array_index(
      card->routing_snks, struct routing_snk, i
    );
    struct alsa_elem *elem = r_snk->elem;

    if (elem->port_category != PC_HW)
      continue;

    // Output gain widgets exist only for analogue outputs, and lr_num is
    // parsed from the trailing number, so "S/PDIF Output 1" and "Analogue
    // Output 1" both have lr_num 1. Without this hw_type check the first
    // PC_HW match wins, and a device whose sink list orders S/PDIF before
    // the analogue outputs (e.g. the Thunderbolt Clarett, sinks ordered by
    // router pin) binds the analogue gain widget's meter to the S/PDIF sink.
    if (elem->hw_type != HW_TYPE_ANALOGUE)
      continue;

    if (elem->lr_num == port_num)
      return r_snk;
  }
  return NULL;
}

// An output's SW/HW switch changed: have its volume and mute widgets
// re-check whether they can be edited
static void sw_hw_changed(struct alsa_elem *sw_hw, void *data) {
  alsa_elem_change(data);
}

// Tie an output's volume and mute controls to its SW/HW switch
static void link_sw_hw(GPtrArray *elems, struct alsa_elem *sw_hw) {
  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->card || elem == sw_hw || elem->lr_num != sw_hw->lr_num ||
        strncmp(elem->name, "Line", 4) != 0)
      continue;

    if (!strstr(elem->name, "Playback Volume") &&
        !strstr(elem->name, "Mute Playback Switch"))
      continue;

    elem->sw_hw_elem = sw_hw;
    alsa_elem_add_callback(sw_hw, sw_hw_changed, elem, NULL);
  }
}

static void add_clock_source_control(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  struct alsa_elem *clock_source = get_elem_by_prefix(elems, "Clock Source");

  if (!clock_source) {
    clock_source = get_elem_by_substr(elems, "Sync Clock Source");

    if (!clock_source)
      return;
  }

  GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_tooltip_text(
    b,
    "Clock Source selects where the interface receives its digital "
    "clock from. If you aren’t using S/PDIF or ADAT inputs, set this "
    "to Internal."
  );
  gtk_box_append(GTK_BOX(global_controls), b);

  GtkWidget *l = gtk_label_new("Clock Source");
  GtkWidget *w = make_drop_down_alsa_elem(clock_source, NULL);
  gtk_widget_add_css_class(w, "clock-source");
  gtk_widget_add_css_class(w, "fixed");

  gtk_box_append(GTK_BOX(b), l);
  gtk_box_append(GTK_BOX(b), w);
}

// Meter Source selects which input bank the front-panel meter bridge
// displays. Present on the Clarett 8PreX (Analogue/S/PDIF/ADAT 1/ADAT 2);
// absent on models with a single meter source, so this is a no-op there.
static void add_meter_source_control(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  struct alsa_elem *meter_source = get_elem_by_prefix(elems, "Meter Source");

  if (!meter_source)
    return;

  GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_tooltip_text(
    b,
    "Meter Source selects which input bank the front-panel level "
    "meters display: Analogue, S/PDIF, ADAT 1, or ADAT 2."
  );
  gtk_box_append(GTK_BOX(global_controls), b);

  GtkWidget *l = gtk_label_new("Meter Source");
  GtkWidget *w = make_drop_down_alsa_elem(meter_source, NULL);
  gtk_widget_add_css_class(w, "meter-source");
  gtk_widget_add_css_class(w, "fixed");

  gtk_box_append(GTK_BOX(b), l);
  gtk_box_append(GTK_BOX(b), w);
}

static void add_sync_status_control(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  struct alsa_elem *sync_status = get_elem_by_name(elems, "Sync Status");

  if (!sync_status) {
    sync_status = get_elem_by_name(elems, "Sample Clock Sync Status");
    if (!sync_status)
      return;
  }

  GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  if (get_elem_by_prefix(elems, "Clock Source")) {
    gtk_widget_set_tooltip_text(
      b,
      "Sync Status indicates if the interface is locked to a valid "
      "digital clock. If you aren’t using S/PDIF or ADAT inputs and "
      "the Sync Status is Unlocked, change the Clock Source to "
      "Internal."
    );
  } else {
    gtk_widget_set_tooltip_text(
      b,
      "Sync Status indicates if the interface is locked to a valid "
      "digital clock. Since the Clock Source is fixed to internal on "
      "this interface, this should stay locked."
    );
  }
  gtk_box_append(GTK_BOX(global_controls), b);

  GtkWidget *l = gtk_label_new("Sync Status");
  gtk_box_append(GTK_BOX(b), l);
  GtkWidget *w = make_boolean_alsa_elem(sync_status, "Unlocked", "Locked");
  gtk_widget_add_css_class(w, "sync-status");
  gtk_widget_add_css_class(w, "fixed");
  gtk_box_append(GTK_BOX(b), w);
}

static void add_power_status_control(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  struct alsa_elem *power_status = get_elem_by_name(
    elems, "Power Status Card Enum"
  );

  if (!power_status)
    return;

  GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_tooltip_text(
    b,
    "Power indicates if the interface is being powered by the USB "
    "bus, an external power supply, or if there is insufficient power "
    "available and the interface has shut down."
  );
  gtk_box_append(GTK_BOX(global_controls), b);

  GtkWidget *l = gtk_label_new("Power");
  gtk_box_append(GTK_BOX(b), l);
  GtkWidget *w = make_drop_down_alsa_elem(power_status, NULL);
  gtk_widget_add_css_class(w, "power-status");
  gtk_widget_add_css_class(w, "fixed");
  gtk_box_append(GTK_BOX(b), w);
}

static void add_sample_rate_control(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_tooltip_text(
    b,
    "The Sample Rate cannot be changed here because it is set by the "
    "application which is using the interface, usually a sound "
    "server like PulseAudio, JACK, or PipeWire. If this shows N/A, "
    "no application is currently using the interface.\n\n"
    "Note that not all features are available on all interfaces at "
    "sample rates above 48kHz. Please refer to the user guide for "
    "your interface for more information."
  );
  gtk_box_append(GTK_BOX(global_controls), b);

  GtkWidget *l = gtk_label_new("Sample Rate");
  gtk_box_append(GTK_BOX(b), l);
  GtkWidget *w = make_sample_rate_widget(card);
  gtk_widget_add_css_class(w, "sample-rate");
  gtk_box_append(GTK_BOX(b), w);
}

static void add_speaker_switching_controls_enum(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  struct alsa_elem *speaker_switching = get_elem_by_name(
    elems, "Speaker Switching Playback Enum"
  );

  if (!speaker_switching)
    return;

  GtkWidget *w = make_dual_boolean_alsa_elems(
    speaker_switching,
    "Speaker Switching",
    "Off", "On", "Main", "Alt"
  );

  gtk_widget_set_tooltip_text(
    w,
    "Speaker Switching lets you swap between two pairs of "
    "monitoring speakers very easily."
  );

  gtk_box_append(GTK_BOX(global_controls), w);
}

static void add_speaker_switching_controls_switches(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  struct alsa_elem *enable = get_elem_by_name(
    elems, "Speaker Switching Playback Switch"
  );
  struct alsa_elem *alt = get_elem_by_name(
    elems, "Speaker Switching Alt Playback Switch"
  );

  if (!enable || !alt)
    return;

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_tooltip_text(
    box,
    "Speaker Switching lets you swap between two pairs of "
    "monitoring speakers very easily."
  );

  GtkWidget *l = gtk_label_new("Speaker Switching");
  GtkWidget *w1 = make_boolean_alsa_elem(enable, "Off", "On");
  GtkWidget *w2 = make_boolean_alsa_elem(alt, "Main", "Alt");

  gtk_widget_add_css_class(w1, "speaker-switching-enable");
  gtk_widget_add_css_class(w2, "speaker-switching-alt");

  gtk_box_append(GTK_BOX(box), l);
  gtk_box_append(GTK_BOX(box), w1);
  gtk_box_append(GTK_BOX(box), w2);
  gtk_box_append(GTK_BOX(global_controls), box);
}

// Check if any Alt Group Output is enabled (Gen 4)
static int has_any_alt_group_enabled(struct alsa_card *card) {
  for (int i = 1; i <= 8; i++) {
    char name[64];
    snprintf(name, sizeof(name), "Alt Group Output %d Playback Switch", i);
    struct alsa_elem *elem = get_elem_by_name(card->elems, name);
    if (elem && alsa_get_elem_value(elem))
      return 1;
  }
  return 0;
}

// Callback to update speaker switching button sensitivity
static void update_speaker_switching_sensitivity(
  struct alsa_elem *elem,
  void             *data
) {
  GtkWidget *button = data;
  struct alsa_card *card = elem->card;

  int enabled = has_any_alt_group_enabled(card);
  gtk_widget_set_sensitive(button, enabled);
}

// Gen 4: Main/Alt selector only (speaker switching is implicit)
static void add_speaker_switching_controls_gen4(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  // Check if this is Gen 4 (has Main/Alt Group controls)
  struct alsa_elem *main_group = get_elem_by_prefix(
    elems, "Main Group Output"
  );
  if (!main_group)
    return;

  struct alsa_elem *alt = get_elem_by_name(
    elems, "Speaker Switching Alt Playback Switch"
  );
  if (!alt)
    return;

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_tooltip_text(
    box,
    "Monitor Group lets you swap between Main and Alt monitor groups. "
    "Configure which outputs belong to each group in the Configuration window."
  );

  GtkWidget *l = gtk_label_new("Monitor Group");
  GtkWidget *w = make_boolean_alsa_elem(alt, "Main", "Alt");

  gtk_widget_add_css_class(w, "speaker-switching-alt");

  // Set initial sensitivity based on whether any Alt output is enabled
  gtk_widget_set_sensitive(w, has_any_alt_group_enabled(card));

  // Register callbacks on Alt Group Output switches to update sensitivity
  for (int i = 1; i <= 8; i++) {
    char name[64];
    snprintf(name, sizeof(name), "Alt Group Output %d Playback Switch", i);
    struct alsa_elem *alt_out = get_elem_by_name(elems, name);
    if (alt_out)
      alsa_elem_add_callback(alt_out, update_speaker_switching_sensitivity, w, NULL);
  }

  gtk_box_append(GTK_BOX(box), l);
  gtk_box_append(GTK_BOX(box), w);
  gtk_box_append(GTK_BOX(global_controls), box);
}

// Structure to track output volume widget and its monitor group elements
struct output_volume_group_data {
  GtkWidget        *widget;
  struct alsa_elem *main_group_switch;
  struct alsa_elem *alt_group_switch;
};

// Check if output is in a monitor group and update widget sensitivity
static void update_output_volume_sensitivity(
  struct alsa_elem *elem,
  void             *data
) {
  struct output_volume_group_data *d = data;

  int in_group = 0;

  if (d->main_group_switch && alsa_get_elem_value(d->main_group_switch))
    in_group = 1;
  if (d->alt_group_switch && alsa_get_elem_value(d->alt_group_switch))
    in_group = 1;

  gtk_widget_set_sensitive(d->widget, !in_group);
}

// Free output volume group data
static void free_output_volume_group_data(void *data) {
  g_free(data);
}

// Get the routing sink for an analogue output by lr_num
static struct routing_snk *get_analogue_output_snk(
  struct alsa_card *card,
  int               lr_num
) {
  if (!card->routing_snks)
    return NULL;

  for (int i = 0; i < card->routing_snks->len; i++) {
    struct routing_snk *snk = &g_array_index(
      card->routing_snks, struct routing_snk, i
    );
    if (snk->elem->port_category == PC_HW &&
        snk->elem->hw_type == HW_TYPE_ANALOGUE &&
        snk->elem->lr_num == lr_num) {
      return snk;
    }
  }
  return NULL;
}

// The SW/HW selector for the analogue output numbered lr_num, or NULL if this device
// has none. Named "Line Out N Volume Control Playback Enum" on the devices that do.
static struct alsa_elem *get_sw_hw_elem(GPtrArray *elems, int lr_num) {
  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->card)
      continue;
    if (!strstr(elem->name, "Volume Control Playback Enum"))
      continue;
    if (elem->lr_num == lr_num)
      return elem;
  }
  return NULL;
}

// Set up monitor group sensitivity tracking for an output volume widget
static void setup_output_volume_monitor_group(
  struct alsa_card *card,
  GtkWidget        *widget,
  int               lr_num
) {
  struct routing_snk *snk = get_analogue_output_snk(card, lr_num);
  if (!snk)
    return;

  // Check if this output has monitor group controls
  if (!snk->main_group_switch && !snk->alt_group_switch)
    return;

  // Create tracking data
  struct output_volume_group_data *data =
    g_malloc(sizeof(struct output_volume_group_data));
  data->widget = widget;
  data->main_group_switch = snk->main_group_switch;
  data->alt_group_switch = snk->alt_group_switch;

  // Register callbacks on the group switches
  if (snk->main_group_switch) {
    alsa_elem_add_callback(
      snk->main_group_switch,
      update_output_volume_sensitivity,
      data,
      NULL
    );
  }
  if (snk->alt_group_switch) {
    alsa_elem_add_callback(
      snk->alt_group_switch,
      update_output_volume_sensitivity,
      data,
      NULL
    );
  }

  // Attach cleanup to the widget
  g_object_weak_ref(
    G_OBJECT(widget),
    (GWeakNotify)free_output_volume_group_data,
    data
  );

  // Set initial sensitivity
  int in_group = 0;
  if (snk->main_group_switch && alsa_get_elem_value(snk->main_group_switch))
    in_group = 1;
  if (snk->alt_group_switch && alsa_get_elem_value(snk->alt_group_switch))
    in_group = 1;
  gtk_widget_set_sensitive(widget, !in_group);
}

// Structure to track monitor group label widget
struct monitor_group_label_data {
  GtkWidget        *label;
  struct alsa_elem *main_group_switch;
  struct alsa_elem *alt_group_switch;
  struct alsa_elem *speaker_switch_alt;
};

// Update monitor group label based on current state
static void update_monitor_group_label(
  struct alsa_elem *elem,
  void             *data
) {
  struct monitor_group_label_data *d = data;

  int in_main = d->main_group_switch &&
                alsa_get_elem_value(d->main_group_switch);
  int in_alt = d->alt_group_switch &&
               alsa_get_elem_value(d->alt_group_switch);

  // If not in any group, hide the label
  if (!in_main && !in_alt) {
    gtk_label_set_text(GTK_LABEL(d->label), "");
    return;
  }

  // Check which group is active (0 = Main, 1 = Alt)
  int alt_active = d->speaker_switch_alt &&
                   alsa_get_elem_value(d->speaker_switch_alt);

  if (in_main && !alt_active) {
    // Active in Main group - green
    gtk_label_set_markup(
      GTK_LABEL(d->label),
      "<span color=\"#4a4\" size=\"small\">Main</span>"
    );
  } else if (in_alt && alt_active) {
    // Active in Alt group - red
    gtk_label_set_markup(
      GTK_LABEL(d->label),
      "<span color=\"#f66\" size=\"small\">Alt</span>"
    );
  } else if (in_main && alt_active) {
    // In Main but Alt is active - dimmed
    gtk_label_set_markup(
      GTK_LABEL(d->label),
      "<span color=\"#666\" size=\"small\">Main</span>"
    );
  } else if (in_alt && !alt_active) {
    // In Alt but Main is active - dimmed
    gtk_label_set_markup(
      GTK_LABEL(d->label),
      "<span color=\"#666\" size=\"small\">Alt</span>"
    );
  }
}

// Free monitor group label data
static void free_monitor_group_label_data(void *data) {
  g_free(data);
}

// Create monitor group indicator label for an output
static GtkWidget *create_monitor_group_label(
  struct alsa_card *card,
  int               lr_num
) {
  struct routing_snk *snk = get_analogue_output_snk(card, lr_num);
  if (!snk)
    return NULL;

  // Check if this output has monitor group controls
  if (!snk->main_group_switch && !snk->alt_group_switch)
    return NULL;

  // Get the speaker switching alt control
  struct alsa_elem *speaker_switch_alt = get_elem_by_name(
    card->elems, "Speaker Switching Alt Playback Switch"
  );

  // Create label widget
  GtkWidget *label = gtk_label_new("");
  gtk_widget_set_halign(label, GTK_ALIGN_CENTER);

  // Create tracking data
  struct monitor_group_label_data *data =
    g_malloc(sizeof(struct monitor_group_label_data));
  data->label = label;
  data->main_group_switch = snk->main_group_switch;
  data->alt_group_switch = snk->alt_group_switch;
  data->speaker_switch_alt = speaker_switch_alt;

  // Register callbacks on all relevant controls
  if (snk->main_group_switch)
    alsa_elem_add_callback(
      snk->main_group_switch, update_monitor_group_label, data, NULL
    );
  if (snk->alt_group_switch)
    alsa_elem_add_callback(
      snk->alt_group_switch, update_monitor_group_label, data, NULL
    );
  if (speaker_switch_alt)
    alsa_elem_add_callback(
      speaker_switch_alt, update_monitor_group_label, data, NULL
    );

  // Attach cleanup to the widget
  g_object_weak_ref(
    G_OBJECT(label),
    (GWeakNotify)free_monitor_group_label_data,
    data
  );

  // Set initial state
  update_monitor_group_label(NULL, data);

  return label;
}

// Output column headers. Each analogue output column is headed by its
// number, except on a Focusrite Red: there the outputs fall into knob groups
// that share a level (Monitor 1-2, each headphone pair), so when every name
// splits cleanly into a group and a short label -- "Monitor 1",
// "Headphones 1 (L)", "Line 3" -- the header becomes two rows: the group
// spanning its columns (row -1), and the short label under it (row 0). Names
// come from the routing sinks' display names, so a rename in the Routing
// window carries through; any name that does not split falls back to plain
// numbers. Other devices keep the numbers: an output there has one role
// per column even where it doubles as a headphone feed.
struct output_header {
  struct alsa_card *card;
  GtkWidget        *grid;
  int               count;
  int               col0;
  GPtrArray        *widgets;
  char            **groups;  // per-column group name, NULL when numbered
};

// Split "<group> <digits>" or "<group> (L)"/"(R)". The group must not
// itself be compound ("Line 3/Headphones", "Line 1 (Main L)").
static int split_output_name(const char *name, char **group, char **label) {
  size_t len = strlen(name);
  const char *sp;

  if (len > 4 && name[len - 4] == ' ' && name[len - 3] == '(' &&
      (name[len - 2] == 'L' || name[len - 2] == 'R') &&
      name[len - 1] == ')') {
    *group = g_strndup(name, len - 4);
    *label = g_strndup(name + len - 2, 1);
  } else if ((sp = strrchr(name, ' ')) && sp[1] &&
             strspn(sp + 1, "0123456789") == strlen(sp + 1)) {
    *group = g_strndup(name, sp - name);
    *label = g_strdup(sp + 1);
  } else {
    return 0;
  }

  if (!**group || strpbrk(*group, "/(")) {
    // clear the caller's pointers too: output_header_build() frees
    // whatever is left in its arrays when a name does not split
    g_clear_pointer(group, g_free);
    g_clear_pointer(label, g_free);
    return 0;
  }
  return 1;
}

static void output_header_attach(
  struct output_header *h,
  GtkWidget            *w,
  int                   col,
  int                   row,
  int                   width
) {
  gtk_grid_attach(GTK_GRID(h->grid), w, col, row, width, 1);
  g_ptr_array_add(h->widgets, w);
}

// Whether analogue output port_num (1-based) has a volume control of its
// own. A knob group's second output has none: its group shares one knob.
static int output_has_volume(struct alsa_card *card, int port_num) {
  for (int i = 0; i < card->elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(card->elems, i);

    if (elem->card && elem->lr_num == port_num &&
        strncmp(elem->name, "Line", 4) == 0 &&
        strstr(elem->name, "Playback Volume"))
      return 1;
  }
  return 0;
}

// The group analogue output port_num (1-based) belongs to, on a card that
// names its outputs in groups (the Focusrite Red); NULL on any other card.
// *pos is its 1-based position in that group and *knob says whether the
// group is a pair sharing one knob (see merge_group_meters()).
char *get_output_group(
  struct alsa_card *card,
  int               port_num,
  int              *pos,
  int              *knob
) {
  if (!alsa_card_is_red(card) ||
      !get_device_port_name(card, PC_HW, HW_TYPE_ANALOGUE, 1, 0))
    return NULL;

  char *names[3] = { NULL, NULL, NULL };   // the outputs before, at, after
  for (int k = 0; k < 3; k++) {
    struct routing_snk *snk = get_analogue_output_snk(card, port_num - 1 + k);
    char *label = NULL;

    if (snk)
      split_output_name(get_routing_snk_display_name(snk), &names[k], &label);
    g_free(label);
  }

  char *group = names[1];
  if (group) {
    *pos = 1;
    for (int n = port_num - 1; n >= 1; n--) {
      struct routing_snk *snk = get_analogue_output_snk(card, n);
      char *g = NULL, *label = NULL;
      int same = snk &&
        split_output_name(get_routing_snk_display_name(snk), &g, &label) &&
        !strcmp(g, group);

      g_free(g);
      g_free(label);
      if (!same)
        break;
      (*pos)++;
    }

    // a pair: its first output has the knob, its second has none
    int first = port_num - *pos + 1;
    int is_pair_first = *pos == 1 && names[2] && !strcmp(names[2], group);
    int is_pair_second = *pos == 2 &&
                         !(names[2] && !strcmp(names[2], group));
    *knob = (is_pair_first || is_pair_second) &&
            output_has_volume(card, first) &&
            !output_has_volume(card, first + 1);
  }
  g_free(names[0]);
  g_free(names[2]);
  return group;
}

// A pair in one group sharing one knob (see merge_group_meters()): its
// channel labels would sit over a single control, so it gets none.
static int output_pair_shares_knob(
  struct output_header *h,
  char                **groups,
  int                   i
) {
  return i + 1 < h->count && !strcmp(groups[i], groups[i + 1]) &&
         output_has_volume(h->card, i + 1) &&
         !output_has_volume(h->card, i + 2);
}

static void output_header_build(struct output_header *h) {
  for (int i = 0; i < h->widgets->len; i++)
    gtk_grid_remove(GTK_GRID(h->grid), g_ptr_array_index(h->widgets, i));
  g_ptr_array_set_size(h->widgets, 0);
  g_strfreev(h->groups);
  h->groups = NULL;

  char **groups = g_new0(char *, h->count);
  char **labels = g_new0(char *, h->count);
  int named = alsa_card_is_red(h->card) &&
              get_device_port_name(h->card, PC_HW, HW_TYPE_ANALOGUE, 1, 0);

  for (int i = 0; named && i < h->count; i++) {
    struct routing_snk *snk = get_analogue_output_snk(h->card, i + 1);

    if (!snk ||
        !split_output_name(
          get_routing_snk_display_name(snk), &groups[i], &labels[i]
        ))
      named = 0;
  }

  if (!named) {
    for (int i = 0; i < h->count; i++) {
      char s[20];

      snprintf(s, 20, "%d", i + 1);
      output_header_attach(h, gtk_label_new(s), i + h->col0, 0, 1);
    }
  } else {
    for (int i = 0; i < h->count; ) {
      int run = 1;

      while (i + run < h->count && !strcmp(groups[i], groups[i + run]))
        run++;
      output_header_attach(
        h, gtk_label_new(groups[i]), i + h->col0, -1, run
      );
      for (int j = i; j < i + run; j++) {
        if (output_pair_shares_knob(h, groups, j)) {
          j++;
          continue;
        }
        output_header_attach(
          h, gtk_label_new(labels[j]), j + h->col0, 0, 1
        );
      }
      i += run;
    }
  }

  for (int i = 0; i < h->count; i++)
    g_free(labels[i]);
  g_free(labels);

  // keep the groups for span_group_controls(); g_strfreev wants a NULL end
  if (named) {
    h->groups = g_renew(char *, groups, h->count + 1);
    h->groups[h->count] = NULL;
  } else {
    for (int i = 0; i < h->count; i++)
      g_free(groups[i]);
    g_free(groups);
  }
}

static void output_header_name_changed(struct alsa_elem *elem, void *data) {
  output_header_build(data);
}

static void output_header_free(void *data) {
  struct output_header *h = data;

  for (int i = 0; i < h->count; i++) {
    struct routing_snk *snk = get_analogue_output_snk(h->card, i + 1);

    if (snk && snk->custom_name_elem)
      alsa_elem_remove_callbacks_by_data(snk->custom_name_elem, h);
  }
  g_ptr_array_free(h->widgets, TRUE);
  g_strfreev(h->groups);
  g_free(h);
}

static struct output_header *create_output_header(
  struct alsa_card *card,
  GtkWidget        *grid,
  int               count,
  int               col0
) {
  struct output_header *h = g_new0(struct output_header, 1);

  h->card = card;
  h->grid = grid;
  h->count = count;
  h->col0 = col0;
  h->widgets = g_ptr_array_new();

  output_header_build(h);

  for (int i = 0; i < count; i++) {
    struct routing_snk *snk = get_analogue_output_snk(card, i + 1);

    if (snk && snk->custom_name_elem)
      alsa_elem_add_callback(
        snk->custom_name_elem, output_header_name_changed, h, NULL
      );
  }
  g_object_weak_ref(G_OBJECT(grid), (GWeakNotify)output_header_free, h);
  return h;
}

// A group whose outputs share one set of controls (the Red's knob groups:
// one fader, mute and dim for Monitor 1-2) carries them on its first
// output only. Stretch each such control across the empty columns to its
// right that belong to the same group, so it sits under the whole group
// rather than under its first channel. Only with a named header, since
// that is what defines the groups.
static void span_group_controls(
  struct output_header *h,
  int                   first_row,
  int                   last_row
) {
  if (!h->groups)
    return;

  GtkLayoutManager *lm = gtk_widget_get_layout_manager(h->grid);

  for (int row = first_row; row <= last_row; row++) {
    for (int i = 0; i < h->count; ) {
      GtkWidget *w = gtk_grid_get_child_at(GTK_GRID(h->grid), i + h->col0, row);
      int j = i + 1;

      if (!w) {
        i++;
        continue;
      }
      while (j < h->count &&
             !strcmp(h->groups[i], h->groups[j]) &&
             !gtk_grid_get_child_at(GTK_GRID(h->grid), j + h->col0, row))
        j++;
      if (j - i > 1)
        gtk_grid_layout_child_set_column_span(
          GTK_GRID_LAYOUT_CHILD(gtk_layout_manager_get_layout_child(lm, w)),
          j - i
        );
      i = j;
    }
  }
}

static struct output_gain_widget *find_output_gain_widget(
  struct alsa_card *card,
  int               port_num
) {
  for (GList *l = card->output_gain_widgets; l; l = l->next) {
    struct output_gain_widget *og = l->data;

    if (og->port_num == port_num)
      return og;
  }
  return NULL;
}

// A knob group with one level control (the Red's Monitor and Headphones
// groups: one fader for a stereo pair) has a fader on its first output
// only, which span_group_controls() stretches across the group. Give that
// fader the second output's level as well, as an inner arc, so the one
// knob meters both channels.
static void merge_group_meters(
  struct alsa_card     *card,
  struct output_header *h
) {
  if (!h->groups)
    return;

  for (int i = 0; i + 1 < h->count; i++) {
    struct output_gain_widget *og = find_output_gain_widget(card, i + 1);

    if (!og || !og->r_snk ||
        strcmp(h->groups[i], h->groups[i + 1]) ||
        find_output_gain_widget(card, i + 2))
      continue;

    struct routing_snk *r_snk2 = get_output_r_snk(card, i + 2);
    GtkWidget *dial = get_gain_dial(og->widget);

    if (!r_snk2 || !dial)
      continue;

    og->r_snk2 = r_snk2;
    gtk_dial_set_level_count(GTK_DIAL(dial), 2);
    i++;
  }
}

static void add_talkback_controls_enum(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  struct alsa_elem *talkback = get_elem_by_name(
    elems, "Talkback Playback Enum"
  );

  if (!talkback)
    return;

  GtkWidget *w = make_dual_boolean_alsa_elems(
    talkback,
    "Talkback",
    "Disabled", "Enabled", "Off", "On"
  );

  gtk_widget_set_tooltip_text(
    w,
    "Talkback lets you add another channel (usually the talkback "
    "mic) to a mix with a button push, usually to talk to "
    "musicians, and without using an additional mic channel."
  );

  gtk_box_append(GTK_BOX(global_controls), w);
}

static void add_talkback_controls_switches(
  struct alsa_card *card,
  GtkWidget        *global_controls
) {
  GPtrArray *elems = card->elems;

  struct alsa_elem *enable = get_elem_by_name(
    elems, "Talkback Enable Playback Switch"
  );
  struct alsa_elem *talk = get_elem_by_name(
    elems, "Talk Playback Switch"
  );

  if (!enable || !talk)
    return;

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_tooltip_text(
    box,
    "Talkback lets you add another channel (usually the talkback "
    "mic) to a mix with a button push, usually to talk to "
    "musicians, and without using an additional mic channel."
  );

  GtkWidget *l = gtk_label_new("Talkback");
  GtkWidget *w1 = make_boolean_alsa_elem(enable, "Disabled", "Enabled");
  GtkWidget *w2 = make_boolean_alsa_elem(talk, "Talk", "Talk");

  gtk_widget_add_css_class(w1, "talkback-enable");
  gtk_widget_add_css_class(w2, "talk");

  gtk_box_append(GTK_BOX(box), l);
  gtk_box_append(GTK_BOX(box), w1);
  gtk_box_append(GTK_BOX(box), w2);
  gtk_box_append(GTK_BOX(global_controls), box);
}

static GtkWidget *create_global_box(GtkWidget *grid, int *x, int orient) {
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
  gtk_widget_set_vexpand(box, TRUE);

  GtkWidget *label = gtk_label_new("Global");
  gtk_widget_add_css_class(label, "controls-label");
  gtk_widget_set_halign(label, GTK_ALIGN_START);
  GtkWidget *controls = gtk_box_new(orient, 15);
  gtk_widget_add_css_class(controls, "controls-content");
  gtk_widget_set_vexpand(controls, TRUE);

  gtk_box_append(GTK_BOX(box), label);
  gtk_box_append(GTK_BOX(box), controls);

  gtk_grid_attach(GTK_GRID(grid), box, *x, 0, 1, 1);

  (*x)++;

  return controls;
}

/* 4th Gen Solo Mix switch */
static void create_input_select_control(
  GPtrArray *elems,
  GtkWidget *input_grid,
  int       *current_row
) {
  struct alsa_elem *elem = get_elem_by_name(elems, "PCM Input Capture Switch");

  if (!elem)
    return;

  GtkWidget *w = make_boolean_alsa_elem(elem, "Mix", "Mix");
  gtk_widget_add_css_class(w, "pcm-input-mix");
  gtk_widget_set_tooltip_text(
    w,
    "Enabling Input Mix selects Mix E/F as the input source for "
    "the PCM 1/2 Inputs rather than the DSP 1/2 Inputs. This is "
    "useful to get a mono mix of both input channels."
  );
  gtk_grid_attach(GTK_GRID(input_grid), w, 0, *current_row, 2, 1);

  (*current_row)++;
}

static void create_input_link_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Link", NULL);
  gtk_widget_add_css_class(w, "input-link");
  gtk_widget_set_hexpand(w, TRUE);

  int from, to;
  get_two_num_from_string(elem->name, &from, &to);

  // skip even numbers
  if (!(from % 2))
    return;

  if (to == -1)
    to = from + 1;

  gtk_grid_attach(GTK_GRID(grid), w, from - 1, current_row, to - from + 1, 1);
}

static void create_input_gain_control(
  struct alsa_card *card,
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_gain_alsa_elem(elem, 0, WIDGET_GAIN_TAPER_LINEAR, 1, TRUE);

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);

  // find the routing source for this input's port number
  // input gains correspond to hardware inputs (PC_HW)
  struct routing_src *r_src = NULL;
  for (int i = 0; i < card->routing_srcs->len; i++) {
    struct routing_src *src = &g_array_index(
      card->routing_srcs, struct routing_src, i
    );
    if (src->port_category == PC_HW && src->port_num == elem->lr_num - 1) {
      r_src = src;
      break;
    }
  }

  // store widget in card's list
  struct input_gain_widget *ig = g_malloc(sizeof(struct input_gain_widget));
  ig->widget = w;
  ig->port_num = elem->lr_num;
  ig->r_src = r_src;
  card->input_gain_widgets = g_list_append(card->input_gain_widgets, ig);
}

static void create_input_autogain_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Autogain", NULL);
  gtk_widget_add_css_class(w, "autogain");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(
    w,
    "Autogain will listen to the input signal for 10 seconds and "
    "automatically set the gain of the input channel to get the "
    "best signal level."
  );

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_autogain_status_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_label_alsa_elem(elem);

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_safe_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Safe", NULL);
  gtk_widget_add_css_class(w, "safe");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(
    w,
    "Enabling Safe Mode prevents the input from clipping by "
    "automatically reducing the gain if the signal is too hot."
  );

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_level_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  // The classic control is {Line, Inst}, for which a single "Inst"
  // toggle says everything. Other sets exist: the Thunderbolt Clarett
  // 8PreX has separate XLR and 1/4" jacks per input, so its preamps
  // select {Mic, Line, Inst} on inputs 1-2 and {Mic, Line} on 3-8 —
  // neither of which a toggle labelled "Inst" can represent. Anything
  // that isn't the classic pair gets a drop-down of its own item names.
  int is_line_inst =
    alsa_get_item_count(elem) == 2 &&
    strcmp(alsa_get_item_name(elem, 1), "Inst") == 0;

  GtkWidget *w = is_line_inst
    ? make_boolean_alsa_elem(elem, "Inst", NULL)
    : make_drop_down_alsa_elem(elem, NULL);
  gtk_widget_add_css_class(w, "inst");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(w, level_descr);

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_air_switch_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Air", NULL);
  gtk_widget_add_css_class(w, "air");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(w, air_descr);

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_air_enum_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_drop_down_alsa_elem(elem, "Air");
  gtk_widget_add_css_class(w, "air");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(w, air_descr);

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_dsp_switch_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Enhance", NULL);
  gtk_widget_add_css_class(w, "dsp");
  gtk_widget_set_hexpand(w, TRUE);
//  gtk_widget_set_tooltip_text(w, dsp_descr);

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_dsp_preset_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_drop_down_alsa_elem(elem, NULL);
  gtk_widget_add_css_class(w, "dsp-preset");
  gtk_widget_set_hexpand(w, TRUE);
//  gtk_widget_set_tooltip_text(w, dsp_descr);

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_mute_switch_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Mute", NULL);
  gtk_widget_add_css_class(w, "input-mute");
  gtk_widget_set_hexpand(w, TRUE);
//  gtk_widget_set_tooltip_text(w, dsp_descr);

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

static void create_input_pad_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Pad", NULL);
  gtk_widget_add_css_class(w, "pad");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(
    w,
    "Enabling Pad engages a 10dB attenuator in the channel, giving "
    "you more headroom for very hot signals."
  );

  gtk_grid_attach(GTK_GRID(grid), w, column_num, current_row, 1, 1);
}

// High-pass filter and phase (polarity) invert: per-preamp switches on the
// Focusrite Red. No other device names a control this way, so the row only
// ever appears there. The two share one row, side by side in a box per input
// column; whichever is created first makes the box.
static void attach_input_pair_button(
  GtkWidget *grid,
  GtkWidget *w,
  int        current_row,
  int        column_num
) {
  GtkWidget *box = gtk_grid_get_child_at(GTK_GRID(grid), column_num, current_row);

  if (!box) {
    box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_box_set_homogeneous(GTK_BOX(box), TRUE);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_grid_attach(GTK_GRID(grid), box, column_num, current_row, 1, 1);
  }
  gtk_box_append(GTK_BOX(box), w);
}

static void create_input_hpf_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "HPF", NULL);
  gtk_widget_add_css_class(w, "hpf");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(
    w,
    "Enabling HPF engages the preamp's high-pass filter, removing "
    "low-frequency rumble and handling noise."
  );

  attach_input_pair_button(grid, w, current_row, column_num);
}

static void create_input_phase_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Ø", NULL);
  gtk_widget_add_css_class(w, "phase");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(
    w,
    "Enabling Phase inverts the polarity of the channel's signal."
  );

  attach_input_pair_button(grid, w, current_row, column_num);
}

static void create_input_gain_switch_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "Gain", NULL);
  gtk_widget_add_css_class(w, "gain-switch");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(
    w,
    "Enabling Gain switches from Low gain input (0dBFS = +16dBu)\n"
    "to High gain input (0dBFS = −10dBV, approx −6dBu)."
  );

  // ignore current_row, always put it in the first row
  gtk_grid_attach(GTK_GRID(grid), w, column_num, 1, 1, 1);
}

static void create_input_phantom_control(
  struct alsa_elem *elem,
  GtkWidget        *grid,
  int               current_row,
  int               column_num
) {
  GtkWidget *w = make_boolean_alsa_elem(elem, "48V", NULL);
  gtk_widget_add_css_class(w, "phantom");
  gtk_widget_set_hexpand(w, TRUE);
  gtk_widget_set_tooltip_text(w, phantom_descr);

  int from, to;
  get_two_num_from_string(elem->name, &from, &to);
  if (to == -1)
    to = from;

  gtk_grid_attach(GTK_GRID(grid), w, from - 1, current_row, to - from + 1, 1);
}

static void create_input_controls_by_type(
  GPtrArray *elems,
  GtkWidget *grid,
  int *current_row,
  char *control,
  void (*create_func)(struct alsa_elem *, GtkWidget *, int, int)
) {
  int count = 0;

  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    // if no card entry, it's an empty slot
    if (!elem->card)
      continue;

    if (!strstr(elem->name, control))
      continue;

    int column_num = get_num_from_string(elem->name) - 1;
    create_func(elem, grid, *current_row, column_num);

    count++;
  }

  // Don't increment row for 4th Gen Solo Inst control so Air control
  // goes next to it
  if (!strcmp(control, "Level Capture Enum") && count == 1)
    return;

  if (count)
    (*current_row)++;
}

// variant that passes card to the callback
static void create_input_controls_by_type_with_card(
  struct alsa_card *card,
  GPtrArray *elems,
  GtkWidget *grid,
  int *current_row,
  char *control,
  void (*create_func)(struct alsa_card *, struct alsa_elem *, GtkWidget *, int, int)
) {
  int count = 0;

  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (!elem->card)
      continue;

    if (!strstr(elem->name, control))
      continue;

    int column_num = get_num_from_string(elem->name) - 1;
    create_func(card, elem, grid, *current_row, column_num);

    count++;
  }

  if (count)
    (*current_row)++;
}

static void create_input_controls(
  struct alsa_card *card,
  GtkWidget        *top,
  int              *x,
  int              input_count
) {
  GPtrArray *elems = card->elems;

  // Only the 18i20 Gen 2 has no input controls
  if (!input_count)
    return;

  struct alsa_elem *input_select_elem =
    get_elem_by_name(elems, "Input Select Capture Enum");

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);

  GtkWidget *label_ic = gtk_label_new("Analogue Inputs");
  gtk_widget_add_css_class(label_ic, "controls-label");
  gtk_widget_set_halign(label_ic, GTK_ALIGN_START);
  gtk_box_append(GTK_BOX(box), label_ic);

  GtkWidget *input_grid = gtk_grid_new();
  gtk_widget_add_css_class(input_grid, "controls-content");
  gtk_grid_set_spacing(GTK_GRID(input_grid), 10);
  gtk_widget_set_hexpand(input_grid, TRUE);
  gtk_widget_set_halign(input_grid, GTK_ALIGN_FILL);
  gtk_widget_set_vexpand(input_grid, TRUE);
  gtk_box_append(GTK_BOX(box), input_grid);

  gtk_grid_attach(GTK_GRID(top), box, *x, 0, 1, 1);

  for (int i = 1; i <= input_count; i++) {
    GtkWidget *label;

    if (input_select_elem) {
      label = make_input_select_alsa_elem(input_select_elem, i);
    } else {
      char s[20];
      snprintf(s, 20, "%d", i);
      label = gtk_label_new(s);
    }
    gtk_grid_attach(GTK_GRID(input_grid), label, i - 1, 0, 1, 1);
  }

  int current_row = 1;

  // 4th Gen Solo, put the Phantom Power control above the Air control
  if (get_elem_by_name(elems, "Direct Monitor Playback Switch")) {
    create_input_controls_by_type(
      elems, input_grid, &current_row,
      "Level Capture Enum", create_input_level_control
    );
    create_input_controls_by_type(
      elems, input_grid, &current_row,
      "Phantom Power Capture Switch", create_input_phantom_control
    );
    create_input_controls_by_type(
      elems, input_grid, &current_row,
      "Air Capture Enum", create_input_air_enum_control
    );

    (*x)++;
    return;
  }

  create_input_select_control(elems, input_grid, &current_row);

  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Link Capture Switch", create_input_link_control
  );
  create_input_controls_by_type_with_card(
    card, elems, input_grid, &current_row,
    "Gain Capture Volume", create_input_gain_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Autogain Capture Switch", create_input_autogain_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Autogain Status Capture Enum", create_input_autogain_status_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Safe Capture Switch", create_input_safe_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Level Capture Enum", create_input_level_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Impedance Switch", create_input_level_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Air Capture Switch", create_input_air_switch_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Air Capture Enum", create_input_air_enum_control
  );
  // HPF and phase on one row: each call advances its own copy of the row
  int hpf_row = current_row;
  create_input_controls_by_type(
    elems, input_grid, &hpf_row,
    "High Pass Filter Capture Switch", create_input_hpf_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Phase Invert Capture Switch", create_input_phase_control
  );
  current_row = MAX(current_row, hpf_row);
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "DSP Capture Switch", create_input_dsp_switch_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "DSP Preset Capture Enum", create_input_dsp_preset_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Mute Capture Switch", create_input_mute_switch_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Pad Capture Switch", create_input_pad_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Pad Switch", create_input_pad_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Gain Switch", create_input_gain_switch_control
  );
  create_input_controls_by_type(
    elems, input_grid, &current_row,
    "Phantom Power Capture Switch", create_input_phantom_control
  );

  (*x)++;
}

static void create_output_controls(
  struct alsa_card *card,
  GtkWidget        *top,
  int              *x,
  int              y,
  int              x_span,
  int              output_count
) {
  GPtrArray *elems = card->elems;

  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);

  GtkWidget *label_oc = gtk_label_new("Analogue Outputs");
  gtk_widget_add_css_class(label_oc, "controls-label");
  gtk_widget_set_halign(label_oc, GTK_ALIGN_START);
  gtk_box_append(GTK_BOX(box), label_oc);

  GtkWidget *output_grid = gtk_grid_new();
  gtk_widget_add_css_class(output_grid, "controls-content");
  gtk_grid_set_spacing(GTK_GRID(output_grid), 10);
  gtk_widget_set_hexpand(output_grid, TRUE);
  gtk_widget_set_vexpand(output_grid, TRUE);
  gtk_box_append(GTK_BOX(box), output_grid);

  gtk_grid_attach(GTK_GRID(top), box, *x, y, x_span, 1);

  /* 4th Gen Solo/2i2 */
  if (get_elem_by_prefix(elems, "Direct Monitor Playback")) {
    struct alsa_elem *elem;

    for (int i = 0; i < 2; i++) {
      char s[20];
      snprintf(s, 20, "%d", i + 1);
      GtkWidget *label = gtk_label_new(s);
      gtk_grid_attach(GTK_GRID(output_grid), label, i, 0, 1, 1);
    }

    /* Solo */

    elem = get_elem_by_name(elems, "Direct Monitor Playback Switch");

    if (elem) {
      GtkWidget *w = make_boolean_alsa_elem(elem, "Direct Monitor", NULL);
      gtk_widget_add_css_class(w, "direct-monitor");
      gtk_widget_set_tooltip_text(
        w,
        "Direct Monitor sends the analogue input signals to the "
        "analogue outputs for zero-latency monitoring."
      );
      gtk_grid_attach(GTK_GRID(output_grid), w, 0, 1, 2, 1);
    }

    /* 2i2 */

    elem = get_elem_by_name(elems, "Direct Monitor Playback Enum");

    if (elem) {
      GtkWidget *w = make_drop_down_alsa_elem(elem, "Direct Monitor");
      gtk_widget_add_css_class(w, "direct-monitor");
      gtk_widget_set_tooltip_text(
        w,
        "Direct Monitor sends the analogue input signals to the "
        "analogue outputs for zero-latency monitoring."
      );
      gtk_grid_attach(GTK_GRID(output_grid), w, 0, 1, 2, 1);
    }

    return;
  }

  int has_sw_hw_ctrls =
    !!get_elem_by_substr(elems, "Volume Control Playback Enum");
  int line_1_col =
    has_sw_hw_ctrls ||
    get_elem_by_name(elems, "Mute Playback Switch") ||
    get_elem_by_name(elems, "Master Playback Switch");

  // Per-output dim (Focusrite Red) takes row 4, level with the global Dim
  // button, and pushes the SW/HW row down to 5. Other devices keep SW/HW
  // on row 4.
  int has_output_dim = 0;
  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);

    if (elem->card && elem->lr_num &&
        strncmp(elem->name, "Line", 4) == 0 &&
        strstr(elem->name, "Dim Playback Switch")) {
      has_output_dim = 1;
      break;
    }
  }
  int sw_hw_row = has_output_dim ? 5 : 4;

  struct output_header *header =
    create_output_header(card, output_grid, output_count, line_1_col);

  // Where the global Mute/Dim go. Normally the left-hand column, beside
  // the HW dial; but on a device whose first output group is "Monitor"
  // (the Focusrite Red, which has no HW dial) they ARE that group's mute
  // and dim, so they go under the Monitor faders instead and
  // span_group_controls() stretches them across the group.
  int monitor_group =
    header->groups && !strcmp(header->groups[0], "Monitor");
  int mute_dim_col = monitor_group ? line_1_col : 0;

  for (int i = 0; i < elems->len; i++) {
    struct alsa_elem *elem = g_ptr_array_index(elems, i);
    GtkWidget *w;

    // if no card entry, it's an empty slot
    if (!elem->card)
      continue;

    // output controls

    // Gen 1 master output control
    if (strcmp(elem->name, "Master Playback Volume") == 0) {
      GtkWidget *l = gtk_label_new("Master");
      gtk_grid_attach(GTK_GRID(output_grid), l, 0, 0, 1, 1);
      w = make_gain_alsa_elem(elem, 1, WIDGET_GAIN_TAPER_LOG, 0, FALSE);
      gtk_widget_set_tooltip_text(w, "Master Volume Control");
      gtk_grid_attach(GTK_GRID(output_grid), w, 0, 2, 1, 1);

    } else if (strncmp(elem->name, "Line", 4) == 0 ||
               (strncmp(elem->name, "Master", 6) == 0 && elem->lr_num) ||
               strncmp(elem->name, "Analogue", 8) == 0) {

      if (strstr(elem->name, "Playback Volume")) {
        w = make_gain_alsa_elem(elem, 1, WIDGET_GAIN_TAPER_LOG, 1, TRUE);
        setup_output_volume_monitor_group(card, w, elem->lr_num);
        gain_set_hw_gate(w, get_sw_hw_elem(elems, elem->lr_num));
        gtk_grid_attach(
          GTK_GRID(output_grid), w, elem->lr_num - 1 + line_1_col, 2, 1, 1
        );

        // store widget in card's list for level updates
        struct routing_snk *r_snk = get_output_r_snk(card, elem->lr_num);
        struct output_gain_widget *og = g_malloc(sizeof(struct output_gain_widget));
        og->widget = w;
        og->port_num = elem->lr_num;
        og->r_snk = r_snk;
        og->r_snk2 = NULL;
        card->output_gain_widgets = g_list_append(card->output_gain_widgets, og);

      } else if (strstr(elem->name, "Dim Playback Switch")) {
        // Per-output dim (Focusrite Red). Its own row, below mute: sharing
        // the mute cell stacked it on top of the mute button.
        w = make_boolean_alsa_elem(
          elem, "*audio-volume-medium", "*audio-volume-low"
        );
        gtk_widget_add_css_class(w, "dim");
        gtk_widget_set_tooltip_text(w, "Dim (lower volume) of this output");
        gtk_grid_attach(
          GTK_GRID(output_grid), w, elem->lr_num - 1 + line_1_col, 4, 1, 1
        );
      } else if (strstr(elem->name, "Playback Switch")) {
        w = make_boolean_alsa_elem(
          elem, "*audio-volume-high", "*audio-volume-muted"
        );
        gtk_widget_add_css_class(w, "mute");
        if (has_sw_hw_ctrls) {
          gtk_widget_set_tooltip_text(
            w,
            "Mute (only available when under software control)"
          );
        } else {
          gtk_widget_set_tooltip_text(w, "Mute");
        }
        gtk_grid_attach(
          GTK_GRID(output_grid), w, elem->lr_num - 1 + line_1_col, 3, 1, 1
        );
      } else if (strstr(elem->name, "Volume Control Playback Enum")) {
        w = make_boolean_alsa_elem(elem, "SW", "HW");
        gtk_widget_add_css_class(w, "sw-hw");
        link_sw_hw(elems, elem);
        gtk_widget_set_tooltip_text(
          w,
          "Set software-controlled (SW) or hardware-controlled (HW) "
          "volume for this analogue output."
        );
        gtk_grid_attach(
          GTK_GRID(output_grid), w, elem->lr_num - 1 + line_1_col, sw_hw_row, 1, 1
        );
      }

    // master output controls
    } else if (strcmp(elem->name, "Master HW Playback Volume") == 0) {
      int gen4 = !!strstr(card->name, "4th Gen");

      GtkWidget *l = gtk_label_new(gen4 ? "Line 1–2" : "HW");
      gtk_grid_attach(GTK_GRID(output_grid), l, 0, 0, 1, 1);
      if (gen4) {
        w = make_gain_alsa_elem(elem, 1, WIDGET_GAIN_TAPER_GEN4_VOLUME, 0, FALSE);
      } else {
        w = make_gain_alsa_elem(elem, 1, WIDGET_GAIN_TAPER_LOG, 0, FALSE);
      }
      gtk_widget_set_tooltip_text(
        w,
        gen4
          ? "This control shows the setting of the master volume "
            "knob, which controls the volume of the analogue line "
            "outputs 1 and 2."
          : "This control shows the setting of the physical "
            "(hardware) volume knob, which controls the volume of "
            "the analogue outputs which have been set to “HW”."
      );
      gtk_grid_attach(GTK_GRID(output_grid), w, 0, 2, 1, 1);
    } else if (strcmp(elem->name, "Headphone Playback Volume") == 0) {
      GtkWidget *l = gtk_label_new("Headphones");
      gtk_widget_set_tooltip_text(
        l,
        "This control shows the setting of the headphone volume knob."
      );
      gtk_grid_attach(GTK_GRID(output_grid), l, 1, 0, 1, 1);
      w = make_gain_alsa_elem(elem, 1, WIDGET_GAIN_TAPER_GEN4_VOLUME, 0, FALSE);
      gtk_grid_attach(GTK_GRID(output_grid), w, 1, 2, 1, 1);
    } else if (strcmp(elem->name, "Mute Playback Switch") == 0) {
      w = make_boolean_alsa_elem(
        elem, "*audio-volume-high", "*audio-volume-muted"
      );
      gtk_widget_add_css_class(w, "mute");
      gtk_widget_set_tooltip_text(
        w, monitor_group
             ? "Mute the Monitor outputs and the outputs set to HW"
             : "Mute HW controlled outputs"
      );
      gtk_grid_attach(GTK_GRID(output_grid), w, mute_dim_col, 3, 1, 1);
    } else if (strcmp(elem->name, "Dim Playback Switch") == 0) {
      w = make_boolean_alsa_elem(
        elem, "*audio-volume-medium", "*audio-volume-low"
      );
      gtk_widget_add_css_class(w, "dim");
      gtk_widget_set_tooltip_text(
        w, monitor_group
             ? "Dim (lower volume) of the Monitor outputs and the outputs set to HW"
             : "Dim (lower volume) of HW controlled outputs"
      );
      gtk_grid_attach(GTK_GRID(output_grid), w, mute_dim_col, 4, 1, 1);
    } else if (strcmp(elem->name, "Speaker Mute Playback Switch") == 0) {
      w = make_boolean_alsa_elem(
        elem, "*audio-volume-high", "*audio-volume-muted"
      );
      gtk_widget_add_css_class(w, "mute");
      gtk_widget_set_tooltip_text(w, "Mute speaker output");
      gtk_grid_attach(GTK_GRID(output_grid), w, 0, 5, 1, 1);
    } else if (strstr(elem->name, "Headphones") &&
               strstr(elem->name, "Mute Playback Switch")) {
      int headphones_num = get_num_from_string(elem->name);
      int column = headphones_num > 0 ? headphones_num : 1;

      w = make_boolean_alsa_elem(
        elem, "*audio-headphones-symbolic", "*audio-headphones-symbolic"
      );
      gtk_widget_add_css_class(w, "mute");

      if (headphones_num > 0) {
        char tooltip[50];
        snprintf(tooltip, 50, "Mute headphones %d output", headphones_num);
        gtk_widget_set_tooltip_text(w, tooltip);
      } else {
        gtk_widget_set_tooltip_text(w, "Mute headphones output");
      }

      gtk_grid_attach(GTK_GRID(output_grid), w, column, 5, 1, 1);
    }
  }

  // Fader, mute, dim and SW/HW rows
  span_group_controls(header, 2, sw_hw_row);
  merge_group_meters(card, header);

  // Add monitor group indicator labels for each output
  for (int i = 0; i < output_count; i++) {
    GtkWidget *label = create_monitor_group_label(card, i + 1);
    if (label) {
      gtk_grid_attach(
        GTK_GRID(output_grid), label, i + line_1_col, 1, 1, 1
      );
    }
  }

  (*x)++;
}

static void create_global_controls(
  struct alsa_card *card,
  GtkWidget        *top,
  int              *x
) {
  int orient = card->has_speaker_switching
    ? GTK_ORIENTATION_HORIZONTAL
    : GTK_ORIENTATION_VERTICAL;
  GtkWidget *global_controls = create_global_box(top, x, orient);
  GtkWidget *column[3];

  for (int i = 0; i < 3; i++)
    column[i] = global_controls;

  if (card->has_speaker_switching) {
    for (int i = 0; i < 3; i++) {
      column[i] = gtk_box_new(GTK_ORIENTATION_VERTICAL, 15);
      gtk_box_append(GTK_BOX(global_controls), column[i]);
    }
  }

  add_clock_source_control(card, column[0]);
  add_sync_status_control(card, column[1]);
  add_power_status_control(card, column[1]);
  add_sample_rate_control(card, column[2]);
  add_meter_source_control(card, column[2]);
  add_speaker_switching_controls_enum(card, column[0]);
  add_speaker_switching_controls_switches(card, column[0]);
  add_speaker_switching_controls_gen4(card, column[0]);
  add_talkback_controls_enum(card, column[1]);
  add_talkback_controls_switches(card, column[1]);

  // Add Presets button if device has a serial number
  if (card->serial && *card->serial) {
    GtkWidget *presets_button = create_presets_button(card);
    gtk_widget_set_valign(presets_button, GTK_ALIGN_END);
    gtk_widget_set_vexpand(presets_button, TRUE);
    gtk_box_append(GTK_BOX(column[2]), presets_button);
  }
}

static GtkWidget *create_main_window_controls(struct alsa_card *card) {
  int x = 0;

  GtkWidget *top = gtk_grid_new();
  gtk_widget_add_css_class(top, "window-content");
  gtk_widget_add_css_class(top, "iface-mixer");

  if (strstr(card->name, "4th Gen") ||
      strstr(card->name, "Gen 4")) {
    gtk_widget_add_css_class(top, "gen4");
  } else if (strstr(card->name, "Scarlett")) {
    gtk_widget_add_css_class(top, "scarlett");
  } else if (strstr(card->name, "Clarett")) {
    gtk_widget_add_css_class(top, "clarett");
  } else if (strstr(card->name, "Vocaster")) {
    gtk_widget_add_css_class(top, "vocaster");
  }

  gtk_grid_set_spacing(GTK_GRID(top), 15);

  int input_count = get_max_elem_by_name(
    card->elems, "Line", "Capture Switch"
  );
  if (!input_count)
    input_count =
      get_max_elem_by_name(card->elems, "Input", "Switch");

  int output_count = get_max_elem_by_name(
    card->elems, "Line", "Playback Volume"
  );
  if (!output_count)
    output_count =
      get_max_elem_by_name(card->elems, "Master", "Playback Volume") * 2;
  if (!output_count)
    output_count =
      get_max_elem_by_name(card->elems, "Analogue", "Playback Volume");

  create_global_controls(card, top, &x);
  create_input_controls(card, top, &x, input_count);

  if (input_count + output_count >= 12) {
    x = 0;
    create_output_controls(card, top, &x, 1, 2, output_count);
  } else {
    create_output_controls(card, top, &x, 0, 1, output_count);
  }

  return top;
}

static gboolean window_routing_close_request(GtkWindow *w, gpointer data) {
  struct alsa_card *card = data;

  gtk_widget_activate_action(
    GTK_WIDGET(card->window_main), "win.routing", NULL
  );
  return true;
}

static gboolean window_mixer_close_request(GtkWindow *w, gpointer data) {
  struct alsa_card *card = data;

  gtk_widget_activate_action(
    GTK_WIDGET(card->window_main), "win.mixer", NULL
  );
  return true;
}

static gboolean window_configuration_close_request(GtkWindow *w, gpointer data) {
  struct alsa_card *card = data;

  gtk_widget_activate_action(
    card->window_main,
    "win.configuration",
    NULL
  );

  return true;
}

static gboolean window_levels_close_request(GtkWindow *w, gpointer data) {
  struct alsa_card *card = data;

  gtk_widget_activate_action(
    GTK_WIDGET(card->window_main), "win.levels", NULL
  );
  return true;
}

static gboolean window_dsp_close_request(GtkWindow *w, gpointer data) {
  struct alsa_card *card = data;

  gtk_widget_activate_action(
    GTK_WIDGET(card->window_main), "win.dsp", NULL
  );
  return true;
}

static gboolean window_preferences_close_request(GtkWindow *w, gpointer data) {
  struct alsa_card *card = data;

  gtk_widget_activate_action(
    GTK_WIDGET(card->window_main), "win.preferences", NULL
  );
  return true;
}

// wrap a scrolled window around the controls
static void create_scrollable_window(GtkWidget *window, GtkWidget *controls) {
  GtkWidget *scrolled_window = gtk_scrolled_window_new();

  gtk_scrolled_window_set_policy(
    GTK_SCROLLED_WINDOW(scrolled_window),
    GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC
  );
  gtk_scrolled_window_set_child(
    GTK_SCROLLED_WINDOW(scrolled_window), controls
  );
  gtk_scrolled_window_set_propagate_natural_height(
    GTK_SCROLLED_WINDOW(scrolled_window), TRUE
  );
  gtk_scrolled_window_set_propagate_natural_width(
    GTK_SCROLLED_WINDOW(scrolled_window), TRUE
  );

  gtk_window_set_child(GTK_WINDOW(window), scrolled_window);
  gtk_window_set_resizable(GTK_WINDOW(window), TRUE);
}

GtkWidget *create_iface_mixer_main(struct alsa_card *card) {

  // clear any existing input gain widgets from previous interface
  for (GList *l = card->input_gain_widgets; l != NULL; l = l->next)
    g_free(l->data);
  g_list_free(card->input_gain_widgets);
  card->input_gain_widgets = NULL;

  // clear any existing output gain widgets from previous interface
  for (GList *l = card->output_gain_widgets; l != NULL; l = l->next)
    g_free(l->data);
  g_list_free(card->output_gain_widgets);
  card->output_gain_widgets = NULL;

  card->has_speaker_switching =
    get_elem_by_name(card->elems, "Speaker Switching Playback Enum") ||
    get_elem_by_name(card->elems, "Speaker Switching Playback Switch");

  card->has_talkback =
    get_elem_by_name(card->elems, "Talkback Playback Enum") ||
    get_elem_by_name(card->elems, "Talkback Enable Playback Switch");

  GtkWidget *top = gtk_frame_new(NULL);
  gtk_widget_add_css_class(top, "window-frame");
  GtkWidget *contents = create_main_window_controls(card);
  gtk_frame_set_child(GTK_FRAME(top), contents);

  GtkWidget *routing_top = create_routing_controls(card);
  if (!routing_top)
    return NULL;

  // initialise level indication for routing lines
  routing_levels_init(card);

  card->window_routing = create_subwindow(
    card, "Routing", G_CALLBACK(window_routing_close_request)
  );

  create_scrollable_window(card->window_routing, routing_top);

  GtkWidget *mixer_top = create_mixer_controls(card);

  card->window_mixer = create_subwindow(
    card, "Mixer", G_CALLBACK(window_mixer_close_request)
  );

  create_scrollable_window(card->window_mixer, mixer_top);

  GtkWidget *levels_top = create_levels_controls(card);

  card->window_levels = create_subwindow(
    card, "Levels", G_CALLBACK(window_levels_close_request)
  );

  gtk_window_set_child(GTK_WINDOW(card->window_levels), levels_top);

  card->window_startup = create_subwindow(
    card, "Startup Configuration", G_CALLBACK(window_startup_close_request)
  );

  GtkWidget *startup = create_startup_controls(card);
  gtk_window_set_child(GTK_WINDOW(card->window_startup), startup);

  card->window_configuration = create_subwindow(
    card, "Configuration", G_CALLBACK(window_configuration_close_request)
  );
  gtk_window_set_resizable(GTK_WINDOW(card->window_configuration), TRUE);

  GtkWidget *configuration = create_configuration_controls(card);
  gtk_window_set_child(GTK_WINDOW(card->window_configuration), configuration);

  // create DSP window if DSP controls are available
  if (get_elem_by_name(card->elems, "Line In 1 DSP Capture Switch")) {
    card->window_dsp = create_subwindow(
      card, "DSP", G_CALLBACK(window_dsp_close_request)
    );

    GtkWidget *dsp = create_dsp_controls(card);
    gtk_window_set_child(GTK_WINDOW(card->window_dsp), dsp);
  }

  card->window_preferences = create_subwindow(
    card, "Preferences",
    G_CALLBACK(window_preferences_close_request)
  );

  GtkWidget *preferences = create_preferences_controls(card);
  gtk_window_set_child(
    GTK_WINDOW(card->window_preferences), preferences
  );

  return top;
}
