/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include <cmath>
#include <cstring>
#include <algorithm>

#include <errno.h>
#include <signal.h>

#include <glib-unix.h>
#include <gst/gst.h>

#include <qmmf-sdk/qmmf_camera_metadata.h>
#include <qmmf-sdk/qmmf_vendor_tag_descriptor.h>

namespace camera = qmmf;

#define DASH_LINE   "----------------------------------------------------------------------"
#define SPACE       "                                                                      "
#define HASH_LINE  "##################################################"
#define EQUAL_LINE "=================================================="
#define DASH_SLINE "--------------------------------------------------"

#define APPEND_SECTION_SEPARATOR(string) \
  g_string_append_printf (string, " %.*s%.*s\n", 39, DASH_SLINE, 40, DASH_SLINE);

#define APPEND_MENU_HEADER(string) \
  g_string_append_printf (string, "\n\n%.*s MENU %.*s\n\n", \
      37, HASH_LINE, 37, HASH_LINE);

#define APPEND_PIPELINE_CONTROLS_SECTION(string) \
  g_string_append_printf (string, " %.*s Pipeline Controls %.*s\n", \
      30, EQUAL_LINE, 30, EQUAL_LINE);

#define APPEND_ELEMENT_PROPERTIES_SECTION(string) \
  g_string_append_printf (string, " %.*s Plugin Properties %.*s\n", \
      30, EQUAL_LINE, 30, EQUAL_LINE);

#define APPEND_PAD_PROPERTIES_SECTION(name, string) \
  g_string_append_printf (string, " %.*s %s Pad %.*s\n", \
      (gint)(36 - strlen(name) / 2), DASH_LINE, name, \
      (gint)(37 - (strlen(name) / 2) - (strlen(name) % 2)), DASH_LINE);

#define APPEND_ELEMENT_SIGNALS_SECTION(string) \
  g_string_append_printf (string, " %.*s Plugin Signals %.*s\n", \
      31, EQUAL_LINE, 32, EQUAL_LINE);

#define APPEND_SCHEDULABLE_PROPERTIES_SECTION(string) \
  g_string_append_printf (string, " %.*s Dynamic Properties %.*s\n", \
      29, EQUAL_LINE, 30, EQUAL_LINE);

#define APPEND_SCHEDULABLE_SIGNALS_SECTION(string) \
  g_string_append_printf (string, " %.*s Single Signals %.*s\n", \
      32, EQUAL_LINE, 31, EQUAL_LINE);

#define APPEND_PAIR_SIGNALS_SECTION(string) \
  g_string_append_printf (string, " %.*s Pair Signals %.*s\n", \
      33, EQUAL_LINE, 32, EQUAL_LINE);

#define APPEND_OTHER_OPTS_SECTION(string) \
  g_string_append_printf (string, " %.*s Other %.*s\n", \
      36, EQUAL_LINE, 36, EQUAL_LINE);

#define GST_PROPERTY_IS_MUTABLE_IN_CURRENT_STATE(pspec, state) \
    ((pspec->flags & GST_PARAM_MUTABLE_PLAYING) ? (state <= GST_STATE_PLAYING) \
        : ((pspec->flags & GST_PARAM_MUTABLE_PAUSED) ? (state <= GST_STATE_PAUSED) \
            : ((pspec->flags & GST_PARAM_MUTABLE_READY) ? (state <= GST_STATE_READY) \
                : (state <= GST_STATE_NULL))))

#define MAX_SIZE                       200
#define NULL_STATE_OPTION              "0"
#define READY_STATE_OPTION             "1"
#define PAUSED_STATE_OPTION            "2"
#define PLAYING_STATE_OPTION           "3"
#define CHECK_METADATA_OPTION          "4"
#define CAPTURE_META_OPTION            "5"

#define PLUGIN_MODE_OPTION             "p"
#define SCHEDULE_OPTION                "s"
#define QUIT_OPTION                    "q"
#define MENU_BACK_OPTION               "b"

// Lead over the last observed frame, so the suggested example frame is still in
// the future once the user has finished typing (~10s at 30fps).
#define SCHEDULE_EXAMPLE_LEAD          300
// Gap in the ltr pair example, small enough to stay inside one GOP.
#define SCHEDULE_LTR_PAIR_EXAMPLE_GAP  3

#define GST_CAMERA_PIPELINE "qtiqmmfsrc name=camera " \
    "camera.video_0 ! video/x-raw(memory:GBM),format=NV12,width=1280,height=720,framerate=30/1 ! " \
    "queue ! appsink name=sink emit-signals=true async=false enable-last-sample=false"

#define GST_CAMERA_PIPELINE_DISPLAY "qtiqmmfsrc name=camera " \
    "camera.video_0 ! video/x-raw(memory:GBM),format=NV12,width=1280,height=720,framerate=30/1 ! " \
    "queue ! appsink name=sink emit-signals=true async=false enable-last-sample=false " \
    "camera.video_1 ! video/x-raw(memory:GBM),format=NV12,width=1280,height=720,framerate=30/1 ! " \
    "queue ! waylandsink fullscreen=true"

#define TERMINATE_MESSAGE      "APP_TERMINATE_MSG"
#define PIPELINE_STATE_MESSAGE "APP_PIPELINE_STATE_MSG"
#define PIPELINE_EOS_MESSAGE   "APP_PIPELINE_EOS_MSG"
#define STDIN_MESSAGE          "APP_STDIN_MSG"

#define GST_APP_CONTEXT_CAST(obj)           ((GstAppContext*) (obj))

typedef enum {
  VIDEO_METADATA_OPTION = 1,
  IMAGE_METADATA_OPTION,
  STATIC_METADATA_OPTION,
  SESSION_METADATA_OPTION
} GstMainMenuOption;

typedef enum {
  LIST_ALL_TAGS = 1,
  DUMP_ALL_TAGS,
  DUMP_CUSTOM_TAGS,
  GET_TAG,
  SET_TAG,
  CAPTURE_TAG
} GstMetadataMenuOption;

typedef enum {
  COLLECT_TAGS = 1,
  APPLY_TAGS
} GstSessMetadataMenuOption;

typedef enum {
  NO_META_OPTION = 1,
  CAPTURE_WITH_META_OPTION,
  DYNAMIC_CAPTURE_WITH_META_OPTION
} GstCaptureModeOption;

typedef enum {
  SCHEDULE_VALUE_MANUAL_OPTION = 1,
  SCHEDULE_VALUE_BIN_FILE_OPTION
} GstScheduleValueSourceOption;

typedef struct {
  // Target frame number.
  guint64  target_frame;
  // TRUE for a signal emission, FALSE for a property set.
  gboolean is_signal;
  // TRUE when value holds a payload: always TRUE for a property set, TRUE
  // for a signal only if it takes a scalar argument.
  gboolean has_value;
  // Property or signal name on the target element.
  gchar   *name;
  // Argument/value to apply; only meaningful when has_value is TRUE.
  GValue   value;
} GstScheduledAction;

typedef struct {
  // Serializes access to the fields below between the streaming thread
  // (frame_scheduler_probe_cb()) and the console/menu thread.
  GMutex      lock;
  // Frame number of the last marked IDR frame.
  guint64     last_mark_idr_frame;
  // Frame number of the most recently observed buffer on the sink pad.
  guint64     last_seen_offset;
  // TRUE once at least one buffer with a valid GST_BUFFER_OFFSET has been
  // observed, i.e. last_seen_offset/last_mark_idr_frame are meaningful.
  gboolean    offset_valid;
  // Queue of pending GstScheduledAction*, sorted by ascending target_frame.
  GList      *pending;
  // Non-owning back-pointer; the scheduler lives in the element's qdata, so
  // taking a reference here would create a cycle.
  GstElement *element;
} GstFrameScheduler;

typedef struct _GstAppContext GstAppContext;

struct _GstAppContext
{
  // Main application event loop.
  GMainLoop   *mloop;

  // GStreamer pipeline instance.
  GstElement  *pipeline;

  // Asynchronous queue thread communication.
  GAsyncQueue *messages;
};

typedef gboolean (*GstSignalFilterFunc) (const GSignalQuery * query);

// Command line option variables
static gboolean eos_on_shutdown = TRUE;
static gboolean display = FALSE;

static GstAppContext *
gst_app_context_new ()
{
  GstAppContext *ctx = NULL;
  g_return_val_if_fail ((ctx = g_new0 (GstAppContext, 1)) != NULL, NULL);

  ctx->mloop = NULL;
  ctx->pipeline = NULL;
  ctx->messages = g_async_queue_new_full ((GDestroyNotify) gst_structure_free);

  return ctx;
}

static void
gst_app_context_free (GstAppContext * ctx)
{
  if (ctx->mloop != NULL)
    g_main_loop_unref (ctx->mloop);

  if (ctx->pipeline != NULL)
    gst_object_unref (ctx->pipeline);

  g_async_queue_unref (ctx->messages);

  g_free (ctx);
  return;
}

static inline gboolean
g_type_is_pointer (GType type)
{
  if (type == G_TYPE_POINTER)
    return FALSE;

  if (G_TYPE_IS_OBJECT (type) || G_TYPE_IS_BOXED (type) ||
      G_TYPE_FUNDAMENTAL (type) == G_TYPE_POINTER)
    return TRUE;

  return FALSE;
}

static void
gst_sample_release (GstSample * sample)
{
  gst_sample_unref (sample);
#if GST_VERSION_MAJOR >= 1 && GST_VERSION_MINOR > 14
  gst_sample_set_buffer (sample, NULL);
#endif
}

static void
gst_camera_metadata_release (gpointer data)
{
  ::camera::CameraMetadata *meta = (::camera::CameraMetadata*) data;
  delete meta;
}

static gboolean
wait_stdin_message (GAsyncQueue * queue, gchar ** input)
{
  GstStructure *message = NULL;

  // Clear input from previous use.
  g_clear_pointer (input, g_free);

  // Block the thread until there's no input from the user
  // or eos/error msg occurs.
  while ((message = (GstStructure *)g_async_queue_pop (queue)) != NULL) {
    if (gst_structure_has_name (message, TERMINATE_MESSAGE)) {
      gst_structure_free (message);
      // Returning FALSE will cause menu thread to terminate.
      return FALSE;
    }

    if (gst_structure_has_name (message, STDIN_MESSAGE))
      *input = g_strdup (gst_structure_get_string (message, "input"));

    if (*input != NULL)
      break;

    // Clear message to terminate the loop after having popped the data.
    gst_structure_free (message);
  }

  gst_structure_free (message);
  return TRUE;
}

static gint
print_pipeline_elements (GstElement * pipeline, GstStructure * plugins,
    const gchar * factory_name)
{
  GString *graph = g_string_new (NULL);
  guint index = 0;

  GstIterator *it = NULL;
  GValue item = G_VALUE_INIT;
  gboolean done = FALSE;

  APPEND_SECTION_SEPARATOR (graph);

  it = gst_bin_iterate_sorted (GST_BIN (pipeline));

  while (!done) {
    switch (gst_iterator_next (it, &item)) {
      case GST_ITERATOR_OK: {
        GstElement *element = GST_ELEMENT (g_value_get_object (&item));
        gchar *name = gst_element_get_name (element);
        gchar *field = g_strdup_printf ("%u", index);

        if ((factory_name == NULL) || (gst_element_get_factory (element) ==
            gst_element_factory_find (factory_name))) {
          gst_structure_set (plugins, field, G_TYPE_STRING, name, NULL);
          g_string_append_printf (graph, "   (%2u) %-25s\n", index, name);

          g_free (field);
          g_free (name);

          g_value_reset (&item);
          index++;
        }

        break;
      }
      case GST_ITERATOR_RESYNC:
        gst_iterator_resync (it);
        break;
      case GST_ITERATOR_ERROR:
      case GST_ITERATOR_DONE:
        done = TRUE;
        break;
    }
  }

  APPEND_SECTION_SEPARATOR (graph);

  g_value_unset (&item);
  gst_iterator_free (it);

  g_print ("%s", graph->str);
  g_string_free (graph, TRUE);

  return index;
}

static GstElement*
get_element_from_pipeline (GstElement * pipeline, const gchar * factory_name)
{
  GstElement *element = NULL;
  GstElementFactory *elem_factory = gst_element_factory_find (factory_name);
  GstIterator *it = NULL;
  GValue value = G_VALUE_INIT;

  // Iterate the pipeline and check factory of each element.
  for (it = gst_bin_iterate_elements (GST_BIN (pipeline));
      gst_iterator_next (it, &value) == GST_ITERATOR_OK;
      g_value_reset (&value)) {
    element = GST_ELEMENT (g_value_get_object (&value));

    if (gst_element_get_factory (element) == elem_factory)
      goto free;
  }
  g_value_reset (&value);
  element = NULL;

free:
  gst_iterator_free (it);
  gst_object_unref (elem_factory);

  return element;
}

static GstElement*
auto_select_qmmf_element_from_pipeline (GstAppContext * appctx, gchar * input)
{
  GstElement *element = NULL;
  GstStructure *plugins = gst_structure_new_empty ("plugins");

  gint index = print_pipeline_elements (appctx->pipeline, plugins, "qtiqmmfsrc");

  g_print ("Auto choose Qmmfsrc index: %s\n", input);

  // Choose index as last choice.
  if (gst_structure_has_field (plugins, input)) {
    const gchar *name = gst_structure_get_string (plugins, input);

    if ((element = gst_bin_get_by_name (GST_BIN (appctx->pipeline), name)) ==
        NULL)
      g_printerr ("Invalid plugin index!\n");

  } else if (!g_str_equal (input, "")) {
    if ((element = gst_bin_get_by_name (GST_BIN (appctx->pipeline), input)) ==
        NULL)
      g_printerr ("Invalid plugin name!\n");
  }

  gst_structure_free (plugins);

exit:
  return element;
}

static GstElement*
select_element_from_pipeline (GstAppContext * appctx,
    const gchar * factory_name, gchar ** chosen_index)
{
  gchar *input = NULL;
  GstElement *element = NULL;
  GstStructure *plugins = gst_structure_new_empty ("plugins");

  // Print a graph with all plugins in the pipeline.
  gint index = print_pipeline_elements (appctx->pipeline, plugins, factory_name);

  if (index == 1) {
    g_print ("\nChoose the only one selection.\n");

    const gchar *name = gst_structure_get_string (plugins, "0");

    if ((element = gst_bin_get_by_name (GST_BIN (appctx->pipeline), name)) ==
        NULL)
      g_printerr ("Invalid plugin index!\n");

    *chosen_index = g_strdup("0");
  } else {
    // Choose a plugin to control.
    g_print ("\nEnter plugin name or its index (or press Enter to return): ");

    // If FALSE is returned termination signal has been issued.
    if (!wait_stdin_message (appctx->messages, &input)) {
      gst_structure_free (plugins);
      goto exit;
    }

    if (gst_structure_has_field (plugins, input)) {
      const gchar *name = gst_structure_get_string (plugins, input);

      if ((element = gst_bin_get_by_name (GST_BIN (appctx->pipeline), name)) ==
          NULL)
        g_printerr ("Invalid plugin index!\n");

    } else if (!g_str_equal (input, "")) {
      if ((element = gst_bin_get_by_name (GST_BIN (appctx->pipeline), input)) ==
          NULL)
        g_printerr ("Invalid plugin name!\n");
    }

    *chosen_index = g_strdup(input);
  }

  gst_structure_free (plugins);

exit:
  g_free (input);
  return element;
}

static void
gst_scheduled_action_free (GstScheduledAction * action)
{
  g_free (action->name);
  if (action->has_value)
    g_value_unset (&action->value);
  g_free (action);
}

static void
frame_scheduler_free (GstFrameScheduler * sched)
{
  g_list_free_full (sched->pending, (GDestroyNotify) gst_scheduled_action_free);
  g_mutex_clear (&sched->lock);
  g_free (sched);
}

static void
apply_scheduled_action (GstElement * element, GstScheduledAction * action)
{
  if (action->is_signal) {
    guint signal_id = g_signal_lookup (action->name,
        G_OBJECT_TYPE (element));
    GSignalQuery query = {};
    GValue arguments[2] = { G_VALUE_INIT, G_VALUE_INIT };
    GValue return_value = G_VALUE_INIT;
    guint n_arguments = 1;

    if (signal_id == 0) {
      g_printerr ("\n[frame-scheduler feedback] Frame %" G_GUINT64_FORMAT
          ": signal '%s' no longer exists on element, skipping\n\n",
          action->target_frame, action->name);
      return;
    }

    g_signal_query (signal_id, &query);

    g_value_init (&arguments[0], GST_TYPE_ELEMENT);
    g_value_set_object (&arguments[0], element);

    if (action->has_value) {
      g_value_init (&arguments[1], G_VALUE_TYPE (&action->value));
      g_value_copy (&action->value, &arguments[1]);
      n_arguments = 2;
    }

    if (query.return_type != G_TYPE_NONE)
      g_value_init (&return_value, query.return_type);

    g_signal_emitv (arguments, signal_id, 0,
        query.return_type != G_TYPE_NONE ? &return_value : NULL);

    if (query.return_type != G_TYPE_NONE) {
      gchar *status = gst_value_serialize (&return_value);

      g_print ("\n[frame-scheduler feedback] Frame %" G_GUINT64_FORMAT
          ": emitted signal '%s', return=%s\n\n", action->target_frame,
          action->name, status);

      g_free (status);
      g_value_unset (&return_value);
    } else {
      g_print ("\n[frame-scheduler feedback] Frame %" G_GUINT64_FORMAT
          ": emitted signal '%s'\n\n", action->target_frame, action->name);
    }

    g_value_unset (&arguments[0]);
    if (n_arguments == 2)
      g_value_unset (&arguments[1]);
  } else {
    g_object_set_property (G_OBJECT (element), action->name, &action->value);

    g_print ("\n[frame-scheduler feedback] Frame %" G_GUINT64_FORMAT
        ": applied property '%s'\n\n", action->target_frame, action->name);
  }
}

static gboolean
action_restarts_gop (const GstScheduledAction * action)
{
  if (action->is_signal)
    return g_strcmp0 (action->name, "trigger-iframe") == 0;

  return g_strcmp0 (action->name, "idr-interval") == 0;
}

static GstPadProbeReturn
frame_scheduler_probe_cb (GstPad * pad, GstPadProbeInfo * info,
    gpointer userdata)
{
  GstFrameScheduler *sched = (GstFrameScheduler *) userdata;
  GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER (info);
  guint64 cur = GST_BUFFER_OFFSET (buffer);
  GList *due = NULL, *stale = NULL, *walk = NULL;

  if (cur == GST_BUFFER_OFFSET_NONE) {
    GST_WARNING_OBJECT (pad, "Upstream did not provide a frame sequence "
        "number (GST_BUFFER_OFFSET_NONE), skipping scheduling check for "
        "this buffer");
    return GST_PAD_PROBE_OK;
  }

  // Phase 1: only detach what is due. Applying an action may block inside
  // the encoder, which must not happen while holding the lock.
  g_mutex_lock (&sched->lock);

  // A frame number below the last one observed means upstream restarted its
  // numbering, so everything still queued refers to the previous run.
  if (sched->offset_valid && cur < sched->last_seen_offset) {
    stale = sched->pending;
    sched->pending = NULL;
    sched->last_mark_idr_frame = 0;
  }

  sched->offset_valid = TRUE;
  sched->last_seen_offset = cur;

  while (sched->pending != NULL) {
    GstScheduledAction *action = (GstScheduledAction *) sched->pending->data;

    if (action->target_frame > cur)
      break;

    if (action->target_frame == cur && action_restarts_gop (action))
      sched->last_mark_idr_frame = cur;

    due = g_list_prepend (due, action);
    sched->pending = g_list_delete_link (sched->pending, sched->pending);
  }

  g_mutex_unlock (&sched->lock);

  if (stale != NULL) {
    g_printerr ("\n\n[frame-scheduler] WARNING: Frame numbering restarted "
        "at %" G_GUINT64_FORMAT ", discarding %u pending action(s) from the "
        "previous run\n", cur, g_list_length (stale));

    g_list_free_full (stale, (GDestroyNotify) gst_scheduled_action_free);
  }

  // Phase 2: apply outside the lock. last_seen_offset was already advanced
  // to cur, so nothing can be queued at or before cur and then missed.
  due = g_list_reverse (due);

  for (walk = due; walk != NULL; walk = walk->next) {
    GstScheduledAction *action = (GstScheduledAction *) walk->data;

    // Offsets are not guaranteed to be contiguous (e.g. dropped frames), so
    // a target_frame can be skipped over instead of ever matching cur.
    if (action->target_frame < cur) {
      g_printerr ("\n\n[frame-scheduler] WARNING: Frame %" G_GUINT64_FORMAT
          " already passed (current frame = %" G_GUINT64_FORMAT "), "
          "skipping %s '%s', value unchanged\n", action->target_frame, cur,
          action->is_signal ? "signal" : "property", action->name);
      continue;
    }

    apply_scheduled_action (sched->element, action);
  }

  g_list_free_full (due, (GDestroyNotify) gst_scheduled_action_free);

  return GST_PAD_PROBE_OK;
}

static GstFrameScheduler *
ensure_frame_scheduler (GstElement * element)
{
  GstFrameScheduler *sched = (GstFrameScheduler *)
      g_object_get_data (G_OBJECT (element), "frame-scheduler");
  GstPad *sinkpad = NULL;

  if (sched != NULL)
    return sched;

  sched = g_new0 (GstFrameScheduler, 1);
  g_mutex_init (&sched->lock);
  sched->last_mark_idr_frame = 0;
  sched->last_seen_offset = 0;
  sched->offset_valid = FALSE;
  sched->pending = NULL;
  sched->element = element;

  sinkpad = gst_element_get_static_pad (element, "sink");
  if (sinkpad == NULL) {
    g_printerr ("ERROR: Element '%s' has no sink pad, cannot install "
        "frame scheduler probe!\n", GST_ELEMENT_NAME (element));
    g_mutex_clear (&sched->lock);
    g_free (sched);
    return NULL;
  }

  gst_pad_add_probe (sinkpad, GST_PAD_PROBE_TYPE_BUFFER,
      frame_scheduler_probe_cb, sched, NULL);

  gst_object_unref (sinkpad);

  g_object_set_data_full (G_OBJECT (element), "frame-scheduler", sched,
      (GDestroyNotify) frame_scheduler_free);

  return sched;
}

static gboolean
frame_scheduler_add (GstFrameScheduler * sched, guint64 target_frame,
    gboolean is_signal, const gchar * name, const GValue * value)
{
  GstScheduledAction *action = NULL;
  GList *cur = NULL, *prev = NULL;

  g_mutex_lock (&sched->lock);

  if (!sched->offset_valid) {
    g_mutex_unlock (&sched->lock);
    g_printerr ("ERROR: Current pipeline upstream does not provide frame "
        "sequence numbers (GST_BUFFER_OFFSET_NONE); frame-scheduled "
        "actions are not available.\n");
    return FALSE;
  }

  if (target_frame <= sched->last_seen_offset) {
    guint64 last_seen = sched->last_seen_offset;
    g_mutex_unlock (&sched->lock);
    g_printerr ("\nWARNING: Target frame %" G_GUINT64_FORMAT " has already "
        "passed (current frame = %" G_GUINT64_FORMAT "), refusing to "
        "schedule.\n\n", target_frame, last_seen);
    return FALSE;
  }

  action = g_new0 (GstScheduledAction, 1);
  action->target_frame = target_frame;
  action->is_signal = is_signal;
  action->name = g_strdup (name);
  action->has_value = (value != NULL);
  if (action->has_value) {
    g_value_init (&action->value, G_VALUE_TYPE (value));
    g_value_copy (value, &action->value);
  }

  // Insert in ascending target_frame order.
  for (cur = sched->pending; cur != NULL; cur = cur->next) {
    GstScheduledAction *other = (GstScheduledAction *) cur->data;
    if (other->target_frame > target_frame)
      break;
    prev = cur;
  }

  if (prev == NULL)
    sched->pending = g_list_prepend (sched->pending, action);
  else
    sched->pending = g_list_insert_before (sched->pending, cur, action);

  g_mutex_unlock (&sched->lock);

  g_print ("Scheduled %s '%s' to fire at frame %" G_GUINT64_FORMAT "\n",
      is_signal ? "signal" : "property", name, target_frame);

  return TRUE;
}

static gboolean
frame_scheduler_remove (GstFrameScheduler * sched, guint64 target_frame,
    gboolean is_signal, const gchar * name)
{
  GList *cur = NULL;
  gboolean removed = FALSE;

  g_mutex_lock (&sched->lock);

  for (cur = sched->pending; cur != NULL; cur = cur->next) {
    GstScheduledAction *action = (GstScheduledAction *) cur->data;

    if (action->target_frame == target_frame &&
        action->is_signal == is_signal &&
        g_strcmp0 (action->name, name) == 0) {
      sched->pending = g_list_delete_link (sched->pending, cur);
      gst_scheduled_action_free (action);
      removed = TRUE;
      break;
    }
  }

  g_mutex_unlock (&sched->lock);

  return removed;
}

static gboolean
frame_scheduler_add_pair (GstFrameScheduler * sched,
    guint64 frame1, const gchar * name1, const GValue * value1,
    guint64 frame2, const gchar * name2, const GValue * value2)
{
  if (!frame_scheduler_add (sched, frame1, TRUE, name1, value1))
    return FALSE;

  if (!frame_scheduler_add (sched, frame2, TRUE, name2, value2)) {
    g_printerr ("Rolling back '%s' since '%s' could not be scheduled.\n",
        name1, name2);
    frame_scheduler_remove (sched, frame1, TRUE, name1);
    return FALSE;
  }

  return TRUE;
}

static gboolean
frame_scheduler_get_last_seen (GstFrameScheduler * sched, guint64 * out)
{
  gboolean valid;

  g_mutex_lock (&sched->lock);
  valid = sched->offset_valid;
  if (valid)
    *out = sched->last_seen_offset;
  g_mutex_unlock (&sched->lock);

  return valid;
}

static guint64
print_current_frame_hint (GstFrameScheduler * sched)
{
  guint64 cur = 0;

  if (!frame_scheduler_get_last_seen (sched, &cur)) {
    g_print ("Current frame: unknown (no frame sequence number observed yet, "
        "is the pipeline PLAYING?)\n");
    return SCHEDULE_EXAMPLE_LEAD;
  }

  g_print ("Current frame: %" G_GUINT64_FORMAT " and increasing -- the target "
      "frame must be well above it\n", cur);

  return cur + SCHEDULE_EXAMPLE_LEAD;
}

// Parses an unsigned value in [0, max]. Rejects leading signs, which
// g_ascii_strtoull() would otherwise wrap modulo 2^64.
static gboolean
parse_strict_uint (const gchar * str, guint64 max, guint64 * out)
{
  gchar *endptr = NULL;
  guint64 val;

  while (g_ascii_isspace (*str))
    str++;

  if (*str == '-' || *str == '+')
    return FALSE;

  errno = 0;
  val = g_ascii_strtoull (str, &endptr, 0);

  if (*endptr != '\0' || str == endptr || errno == ERANGE || val > max)
    return FALSE;

  *out = val;
  return TRUE;
}

static gboolean
prompt_array_value_source (GAsyncQueue * messages, gboolean * use_bin_file)
{
  gchar *source = NULL;
  gboolean active;

  g_print ("Value source - (%d) Direct input  (%d) Bin file path "
      "(default: direct input): ", SCHEDULE_VALUE_MANUAL_OPTION,
      SCHEDULE_VALUE_BIN_FILE_OPTION);

  active = wait_stdin_message (messages, &source);
  if (active)
    *use_bin_file = (g_ascii_strtoll (source, NULL, 0) ==
        SCHEDULE_VALUE_BIN_FILE_OPTION);

  g_free (source);
  return active;
}

static gboolean
build_array_gvalue_from_bin (GParamSpec * pspec, const gchar * bin_path,
    GValue * out_value, GError ** error)
{
  GstParamSpecArray *parray = GST_PARAM_SPEC_ARRAY_LIST (pspec);
  GParamSpec *element_spec = parray->element_spec;
  GType element_type = G_PARAM_SPEC_VALUE_TYPE (element_spec);
  gchar *data = NULL;
  gsize len = 0, elem_size = 0, count = 0, idx = 0;

  if (element_type == GST_TYPE_ARRAY) {
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "Property '%s' has nested array elements, bin file input is not "
        "supported for nested arrays", pspec->name);
    return FALSE;
  }

  switch (element_type) {
    case G_TYPE_CHAR:
    case G_TYPE_UCHAR:
      elem_size = 1;
      break;
    case G_TYPE_INT:
    case G_TYPE_UINT:
    case G_TYPE_FLOAT:
      elem_size = 4;
      break;
    case G_TYPE_INT64:
    case G_TYPE_UINT64:
    case G_TYPE_DOUBLE:
      elem_size = 8;
      break;
    default:
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
          "Property '%s' has unsupported element type '%s' for bin file "
          "input", pspec->name, g_type_name (element_type));
      return FALSE;
  }

  if (!g_file_get_contents (bin_path, &data, &len, error))
    return FALSE;

  if (len == 0) {
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "Bin file '%s' is empty", bin_path);
    g_free (data);
    return FALSE;
  }

  if (len % elem_size != 0) {
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "Bin file '%s' length (%" G_GSIZE_FORMAT " bytes) is not a "
        "multiple of the element size (%" G_GSIZE_FORMAT " bytes) for "
        "property '%s'", bin_path, len, elem_size, pspec->name);
    g_free (data);
    return FALSE;
  }

  count = len / elem_size;

  g_value_init (out_value, GST_TYPE_ARRAY);

  for (idx = 0; idx < count; idx++) {
    GValue elem = G_VALUE_INIT;
    const guint8 *p = (const guint8 *) data + idx * elem_size;

    g_value_init (&elem, element_type);

    switch (element_type) {
      case G_TYPE_CHAR:
        g_value_set_schar (&elem, *(const gint8 *) p);
        break;
      case G_TYPE_UCHAR:
        g_value_set_uchar (&elem, *(const guint8 *) p);
        break;
      case G_TYPE_INT:
        g_value_set_int (&elem, *(const gint32 *) p);
        break;
      case G_TYPE_UINT:
        g_value_set_uint (&elem, *(const guint32 *) p);
        break;
      case G_TYPE_FLOAT:
        g_value_set_float (&elem, *(const gfloat *) p);
        break;
      case G_TYPE_INT64:
        g_value_set_int64 (&elem, *(const gint64 *) p);
        break;
      case G_TYPE_UINT64:
        g_value_set_uint64 (&elem, *(const guint64 *) p);
        break;
      case G_TYPE_DOUBLE:
        g_value_set_double (&elem, *(const gdouble *) p);
        break;
      default:
        g_assert_not_reached ();
    }

    gst_value_array_append_and_take_value (out_value, &elem);
  }

  g_free (data);

  return TRUE;
}

static gboolean
validate_same_gop (GstElement * element, GstFrameScheduler * sched,
    gint idr_interval, guint64 f1, guint64 f2, GError ** error)
{
  guint64 base = 0;
  guint64 interval, gop1, gop2;

  g_mutex_lock (&sched->lock);

  if (!sched->offset_valid) {
    g_mutex_unlock (&sched->lock);
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "No frame sequence number has been observed yet (pipeline not "
        "PLAYING?), cannot validate GOP membership");
    return FALSE;
  }

  base = sched->last_mark_idr_frame;
  g_mutex_unlock (&sched->lock);

  if (f1 >= f2) {
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "Frame %" G_GUINT64_FORMAT " must be strictly before frame %"
        G_GUINT64_FORMAT, f1, f2);
    return FALSE;
  }

  if (idr_interval == -1) {
    // Only the very first frame is IDR, so the whole stream is one GOP.
    return TRUE;
  }

  if (idr_interval == 0 || idr_interval == 1) {
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "idr-interval is %d (every frame is an IDR/I frame), two distinct "
        "frames can never be in the same GOP", idr_interval);
    return FALSE;
  }

  if (idr_interval < -1) {
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "idr-interval has an unexpected negative value (%d), cannot "
        "compute GOP membership", idr_interval);
    return FALSE;
  }

  if (idr_interval == G_MAXINT) {
    GstPad *sinkpad = gst_element_get_static_pad (element, "sink");
    GstCaps *caps = (sinkpad != NULL) ?
        gst_pad_get_current_caps (sinkpad) : NULL;
    GstStructure *structure = (caps != NULL) ?
        gst_caps_get_structure (caps, 0) : NULL;
    gint fps_n = 0, fps_d = 1;
    gdouble framerate = 0.0;

    if (sinkpad != NULL)
      gst_object_unref (sinkpad);

    if (structure == NULL ||
        !gst_structure_get_fraction (structure, "framerate", &fps_n, &fps_d) ||
        fps_n <= 0 || fps_d <= 0) {
      if (caps != NULL)
        gst_caps_unref (caps);
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
          "idr-interval is the component default (0x%x) and the element's "
          "sink pad has no negotiated framerate yet, cannot approximate "
          "GOP periodicity", idr_interval);
      return FALSE;
    }

    gst_util_fraction_to_double (fps_n, fps_d, &framerate);
    gst_caps_unref (caps);

    idr_interval = (gint) (framerate + 0.5);

    if (idr_interval <= 1) {
      g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
          "Negotiated framerate (%.2f fps) is too low to approximate the "
          "component default GOP periodicity, cannot validate GOP "
          "membership", framerate);
      return FALSE;
    }
  }

  if (f1 < base || f2 < base) {
    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "Target frame is before the scheduler's observed GOP origin "
        "(base frame = %" G_GUINT64_FORMAT "), cannot compute GOP "
        "membership", base);
    return FALSE;
  }

  interval = (guint64) idr_interval;
  gop1 = (f1 - base) / interval;
  gop2 = (f2 - base) / interval;

  if (gop1 != gop2) {
    guint64 gop1_start = base + gop1 * interval;
    guint64 gop2_start = base + gop2 * interval;

    g_set_error (error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
        "Frames %" G_GUINT64_FORMAT " and %" G_GUINT64_FORMAT " fall in "
        "different GOPs: [%" G_GUINT64_FORMAT ", %" G_GUINT64_FORMAT "] "
        "vs [%" G_GUINT64_FORMAT ", %" G_GUINT64_FORMAT "]",
        f1, f2, gop1_start, gop1_start + interval - 1,
        gop2_start, gop2_start + interval - 1);
    return FALSE;
  }

  return TRUE;
}

// Expand handle_interrupt_signal following gst-pipeline-app.
static gboolean
handle_interrupt_signal (gpointer userdata)
{
  GstAppContext *appctx = GST_APP_CONTEXT_CAST (userdata);
  GstState state = GST_STATE_VOID_PENDING;
  static gboolean waiting_eos = FALSE;

  // Signal menu thread to quit.
  g_async_queue_push (appctx->messages,
      gst_structure_new_empty (TERMINATE_MESSAGE));

  // Get the current state of the pipeline.
  gst_element_get_state (appctx->pipeline, &state, NULL, 0);

  if (eos_on_shutdown && !waiting_eos && (state == GST_STATE_PLAYING)) {
    g_print ("\nEOS enabled -- Sending EOS on the pipeline\n");

    gst_element_post_message (GST_ELEMENT (appctx->pipeline),
        gst_message_new_custom (GST_MESSAGE_EOS, GST_OBJECT (appctx->pipeline),
            gst_structure_new_empty ("GST_PIPELINE_INTERRUPT")));

    g_print ("\nWaiting for EOS ...\n");
    waiting_eos = TRUE;
  } else if (eos_on_shutdown && waiting_eos) {
    g_print ("\nInterrupt while waiting for EOS - quit main loop...\n");

    gst_element_set_state (appctx->pipeline, GST_STATE_NULL);
    g_main_loop_quit (appctx->mloop);

    waiting_eos = FALSE;
  } else {
    g_print ("\n\nReceived an interrupt signal, stopping pipeline ...\n");
    gst_element_set_state (appctx->pipeline, GST_STATE_NULL);
    g_main_loop_quit (appctx->mloop);
  }

  return TRUE;
}

static gboolean
handle_bus_message (GstBus * bus, GstMessage * message, gpointer userdata)
{
  GstAppContext *appctx = GST_APP_CONTEXT_CAST (userdata);
  static GstState target_state = GST_STATE_VOID_PENDING;
  static gboolean in_progress = FALSE, buffering = FALSE;

  switch (GST_MESSAGE_TYPE (message)) {
    case GST_MESSAGE_ERROR: {
      GError *error = NULL;
      gchar *debug = NULL;

      g_print ("\n\n");
      gst_message_parse_error (message, &error, &debug);
      gst_object_default_error (GST_MESSAGE_SRC (message), error, debug);

      g_free (debug);
      g_error_free (error);

      g_print ("\nSetting pipeline to NULL ...\n");
      gst_element_set_state (appctx->pipeline, GST_STATE_NULL);

      g_async_queue_push (appctx->messages,
          gst_structure_new_empty (TERMINATE_MESSAGE));
      g_main_loop_quit (appctx->mloop);
      break;
    }
    case GST_MESSAGE_WARNING: {
      GError *error = NULL;
      gchar *debug = NULL;

      g_print ("\n\n");
      gst_message_parse_warning (message, &error, &debug);
      gst_object_default_error (GST_MESSAGE_SRC (message), error, debug);

      g_free (debug);
      g_error_free (error);

      break;
    }
    case GST_MESSAGE_EOS: {
      g_print ("\nReceived End-of-Stream from '%s' ...\n",
          GST_MESSAGE_SRC_NAME (message));

      g_async_queue_push (appctx->messages,
          gst_structure_new_empty (PIPELINE_EOS_MESSAGE));

      // Stop pipeline and quit main loop in case user interrupt has been sent.
      gst_element_set_state (appctx->pipeline, GST_STATE_NULL);
      g_main_loop_quit (appctx->mloop);
      break;
    }
    case GST_MESSAGE_REQUEST_STATE: {
      gchar *name = gst_object_get_path_string (GST_MESSAGE_SRC (message));
      GstState state;

      gst_message_parse_request_state (message, &state);
      g_print ("\nSetting pipeline state to %s as requested by %s...\n",
          gst_element_state_get_name (state), name);

      gst_element_set_state (appctx->pipeline, state);
      target_state = state;

      g_free (name);

      break;
    }
    case GST_MESSAGE_STATE_CHANGED: {
      GstState oldstate, newstate, pending;

      // Handle state changes only for the pipeline.
      if (GST_MESSAGE_SRC (message) != GST_OBJECT_CAST (appctx->pipeline))
        break;

      gst_message_parse_state_changed (message, &oldstate, &newstate, &pending);
      g_print ("\nPipeline state changed from %s to %s, pending: %s\n",
          gst_element_state_get_name (oldstate),
          gst_element_state_get_name (newstate),
          gst_element_state_get_name (pending));

      g_async_queue_push (appctx->messages, gst_structure_new (
          PIPELINE_STATE_MESSAGE, "new", G_TYPE_UINT, newstate,
          "pending", G_TYPE_UINT, pending, NULL));

      break;
    }
    case GST_MESSAGE_BUFFERING: {
      gint percent = 0;

      gst_message_parse_buffering (message, &percent);
      g_print ("\nBuffering... %d%%  \r", percent);

      if (percent == 100) {
        // Clear the BUFFERING status.
        buffering = FALSE;

        // Done buffering, if the pending state is playing, go back.
        if (target_state == GST_STATE_PLAYING) {
          g_print ("\nFinished buffering, setting state to PLAYING.\n");
          gst_element_set_state (appctx->pipeline, GST_STATE_PLAYING);
        }
      } else {
        // Busy buffering...
        gst_element_get_state (appctx->pipeline, NULL, &target_state, 0);

        if (!buffering && target_state == GST_STATE_PLAYING) {
          g_print ("\nBuffering, setting pipeline to PAUSED state.\n");
          gst_element_set_state (appctx->pipeline, GST_STATE_PAUSED);
          target_state = GST_STATE_PAUSED;
        }

        buffering = TRUE;
      }

      break;
    }
    case GST_MESSAGE_PROGRESS: {
      GstProgressType type;
      gchar *code = NULL, *text = NULL;

      gst_message_parse_progress (message, &type, &code, &text);
      g_print ("\nProgress: (%s) %s\n", code, text);

      switch (type) {
        case GST_PROGRESS_TYPE_START:
        case GST_PROGRESS_TYPE_CONTINUE:
          in_progress = TRUE;
          break;
        case GST_PROGRESS_TYPE_COMPLETE:
        case GST_PROGRESS_TYPE_CANCELED:
        case GST_PROGRESS_TYPE_ERROR:
          in_progress = FALSE;
          break;
      }

      g_free (code);
      g_free (text);

      break;
    }
    default:
      break;
  }

  return TRUE;
}

static gboolean
handle_stdin_source (GIOChannel * source, GIOCondition condition,
    gpointer userdata)
{
  GstAppContext *appctx = GST_APP_CONTEXT_CAST (userdata);
  gchar *input = NULL;
  GIOStatus status = G_IO_STATUS_NORMAL;

  do {
    GError *error = NULL;
    status = g_io_channel_read_line (source, &input, NULL, NULL, &error);

    if ((G_IO_STATUS_ERROR == status) && (error != NULL)) {
      g_printerr ("ERROR: Failed to parse command line options: %s!\n",
           GST_STR_NULL (error->message));
      g_clear_error (&error);

      return FALSE;
    } else if ((G_IO_STATUS_ERROR == status) && (NULL == error)) {
      g_printerr ("ERROR: Unknown error!\n");

      return FALSE;
    } else if ((G_IO_STATUS_AGAIN != status) && (NULL == input)) {
      g_printerr ("ERROR: Input is NULL!\n");

      return FALSE;
    }
  } while (status == G_IO_STATUS_AGAIN);

  if (strlen (input) > 1)
    input = g_strchomp (input);

  // Push stdin string into the inputs queue.
  g_async_queue_push (appctx->messages, gst_structure_new (STDIN_MESSAGE,
      "input", G_TYPE_STRING, input, NULL));
  g_free (input);

  return TRUE;
}

static GstFlowReturn
new_sample (GstElement * element, gpointer userdata)
{
  FILE* ts_file = (FILE*) userdata;
  GstSample *sample = NULL;
  GstBuffer *buffer = NULL;
  gchar *output = NULL;
  GstMapInfo info;
  guint64 timestamp = 0;

  // New sample is available, retrieve the buffer from the sink.
  g_signal_emit_by_name (element, "pull-sample", &sample);

  if (sample == NULL) {
    g_printerr ("ERROR: Pulled sample is NULL!\n");
    return GST_FLOW_ERROR;
  }

  if (ts_file == NULL) {
    gst_sample_release (sample);
    return GST_FLOW_OK;
  }

  if ((buffer = gst_sample_get_buffer (sample)) == NULL) {
    g_printerr ("ERROR: Pulled buffer is NULL!\n");
    gst_sample_release (sample);
    return GST_FLOW_ERROR;
  }

  if (!gst_buffer_map (buffer, &info, GST_MAP_READ)) {
    g_printerr ("ERROR: Failed to map the pulled buffer!\n");
    gst_sample_release (sample);
    return GST_FLOW_ERROR;
  }

  // Extract the original camera timestamp and dump to a file.
  timestamp = GST_BUFFER_OFFSET_END (buffer);

  output = g_strdup_printf ("Camera timestamp: %" G_GUINT64_FORMAT "\n",
      timestamp);
  fputs (output, ts_file);
  g_free (output);

  gst_buffer_unmap (buffer, &info);
  gst_sample_release (sample);

  return GST_FLOW_OK;
}

static gboolean
wait_pipeline_eos_message (GAsyncQueue * messages)
{
  GstStructure *message = NULL;

  // Wait for either a PIPELINE_EOS or TERMINATE message.
  while ((message = (GstStructure*) g_async_queue_pop (messages)) != NULL) {
    if (gst_structure_has_name (message, TERMINATE_MESSAGE)) {
      gst_structure_free (message);
      return FALSE;
    }

    if (gst_structure_has_name (message, PIPELINE_EOS_MESSAGE))
      break;

    gst_structure_free (message);
  }

  gst_structure_free (message);
  return TRUE;
}

static gboolean
wait_pipeline_state_message (GAsyncQueue * messages, GstState state)
{
  GstStructure *message = NULL;

  // Pipeline does not notify us when changing to NULL state, skip wait.
  if (state == GST_STATE_NULL)
    return TRUE;

  // Wait for either a PIPELINE_STATE or TERMINATE message.
  while ((message = (GstStructure*) g_async_queue_pop (messages)) != NULL) {
    if (gst_structure_has_name (message, TERMINATE_MESSAGE)) {
      gst_structure_free (message);
      return FALSE;
    }

    if (gst_structure_has_name (message, PIPELINE_STATE_MESSAGE)) {
      GstState newstate = GST_STATE_VOID_PENDING;
      gst_structure_get_uint (message, "new", (guint*) &newstate);

      if (newstate == state)
        break;
    }
    gst_structure_free (message);
  }
  gst_structure_free (message);
  return TRUE;
}

static gboolean
update_pipeline_state (GstElement * pipeline, GAsyncQueue * messages,
    GstState state)
{
  GstStateChangeReturn ret = GST_STATE_CHANGE_FAILURE;
  GstState current, pending;

  // First check current and pending states of the pipeline.
  ret = gst_element_get_state (pipeline, &current, &pending, 0);

  if (ret == GST_STATE_CHANGE_FAILURE) {
    g_printerr ("ERROR: Failed to retrieve pipeline state!\n");
    return TRUE;
  }

  if (state == current) {
    g_print ("Already in %s state\n", gst_element_state_get_name (state));
    return TRUE;
  } else if (state == pending) {
    g_print ("Pending %s state\n", gst_element_state_get_name (state));
    return TRUE;
  }

  // Check whether to send an EOS event on the pipeline.
  if (eos_on_shutdown &&
      (current == GST_STATE_PLAYING) && (state == GST_STATE_NULL)) {
    g_print ("EOS enabled -- Sending EOS on the pipeline\n");

    if (!gst_element_send_event (pipeline, gst_event_new_eos ())) {
      g_printerr ("ERROR: Failed to send EOS event!");
      return TRUE;
    }

    if (!wait_pipeline_eos_message (messages))
      return FALSE;
  }

  g_print ("Setting pipeline to %s\n", gst_element_state_get_name (state));
  ret = gst_element_set_state (pipeline, state);

  switch (ret) {
    case GST_STATE_CHANGE_FAILURE:
      g_printerr ("ERROR: Failed to transition to %s state!\n",
          gst_element_state_get_name (state));

      return TRUE;
    case GST_STATE_CHANGE_NO_PREROLL:
      g_print ("Pipeline is live and does not need PREROLL.\n");
      break;
    case GST_STATE_CHANGE_ASYNC:
      g_print ("Pipeline is PREROLLING ...\n");
      ret = gst_element_get_state (pipeline, NULL, NULL, GST_CLOCK_TIME_NONE);

      if (ret == GST_STATE_CHANGE_FAILURE) {
        g_printerr ("ERROR: Pipeline failed to PREROLL!\n");
        return TRUE;
      }

      break;
    case GST_STATE_CHANGE_SUCCESS:
      g_print ("Pipeline state change was successful\n");
      break;
  }

  if (!wait_pipeline_state_message (messages, state))
    return FALSE;

  return TRUE;
}

static gboolean
validate_input_tag (gchar * input, gchar ** section, gchar ** tag)
{
  // Extract section name and tag name from user's input.
  gchar **split_input;

  g_strstrip (input);
  split_input = g_strsplit (input, " ", 2);

  if (g_strv_length (split_input) < 2) {
    g_print ("Tag and section name not in correct format.\n");
    g_strfreev (split_input);

    return FALSE;
  } else {
    *section = split_input[0];
    *tag = split_input[1];

    g_strstrip (*section);
    g_strstrip (*tag);
    return TRUE;
  }
}

static gint
find_tag_by_name (const gchar * section_name, const gchar * tag_name,
    ::camera::CameraMetadata * meta, guint32 * tag_id)
{
  gchar *tag = NULL;
  gint tag_type = -1;
  const std::shared_ptr<::camera::VendorTagDescriptor> vtags =
     ::camera::VendorTagDescriptor::getGlobalVendorTagDescriptor();

  if (vtags.get() == NULL) {
    GST_WARNING ("Failed to retrieve Global Vendor Tag Descriptor!");
    return -1;
  }

  // Retrieve tag ID of the tag.
  tag = g_strconcat (section_name, ".", tag_name, NULL);
  if (meta->getTagFromName (tag, vtags.get(), tag_id) != 0) {
    g_print ("Unable to locate tag %s\n", tag);
    g_free (tag);
    return -1;
  }
  g_free (tag);

  // Determine data type of the tag.
  if (*tag_id < VENDOR_SECTION_START)
    tag_type = get_camera_metadata_tag_type (*tag_id);
  else
    tag_type = vtags->getTagType (*tag_id);

  return tag_type;
}

static gint
get_tag_typechar (const gchar * section_name, const gchar * tag_name,
    ::camera::CameraMetadata * meta, gchar ** type, guint32 * tag_id)
{
  gchar *tag_value = NULL;
  status_t status = 0;
  gint tag_type = -1;

  if ((tag_type =
      find_tag_by_name (section_name, tag_name, meta, tag_id)) == -1)
    return -1;

  switch (tag_type) {
    case TYPE_BYTE:
      *type = g_strdup ("Unsigned Int8");
      break;
    case TYPE_INT32:
      *type = g_strdup ("Int32");
      break;
    case TYPE_FLOAT:
      *type = g_strdup ("Float");
      break;
    case TYPE_INT64:
      *type = g_strdup ("Int64");
      break;
    case TYPE_DOUBLE:
      *type = g_strdup ("Double");
      break;
    case TYPE_RATIONAL:
      *type = g_strdup ("Fraction");
      break;
    default:
      *type = NULL;
      g_print ("Invalid type\n");
      break;
  }

  if ((-1 == tag_type) || (-1 == *tag_id)) {
    g_print ("Cannot find tag_type or tag_id.\n");
    *type = g_strdup ("null");
  }

  return tag_type;
}

static gchar*
get_tag (const gchar * section_name, const gchar * tag_name,
    ::camera::CameraMetadata * meta, gchar ** type)
{
  gchar *tag_value = NULL;
  GString *tag_value_gstr = g_string_new (NULL);
  status_t status = 0;
  guint32 tag_id = 0;
  gint tag_type = -1;

  if ((tag_type =
      find_tag_by_name (section_name, tag_name, meta, &tag_id)) == -1)
    return NULL;

  switch (tag_type) {
    case TYPE_BYTE:
      *type = g_strdup ("Unsigned Int8");
      if (meta->exists (tag_id)) {
        if (meta->find (tag_id).count == 1) {
          guint8 value = meta->find (tag_id).data.u8[0];
          tag_value = g_strdup_printf ("%" G_GUINT16_FORMAT, value);
        } else {
          tag_value_gstr = g_string_new ("<");
          for (guint i = 0; i < meta->find (tag_id).count; i++) {
            g_string_append_printf (tag_value_gstr, "%" G_GUINT16_FORMAT,
                meta->find (tag_id).data.u8[i]);
            if (i != meta->find (tag_id).count - 1)
              g_string_append(tag_value_gstr, ",");
          }
          g_string_append(tag_value_gstr, ">");
          tag_value = tag_value_gstr->str;
        }
      }
      break;
    case TYPE_INT32:
      *type = g_strdup ("Int32");
      if (meta->exists (tag_id)) {
        if (meta->find (tag_id).count == 1) {
          gint32 value = meta->find (tag_id).data.i32[0];
          tag_value = g_strdup_printf ("%" G_GINT32_FORMAT, value);
        } else {
          tag_value_gstr = g_string_new ("<");
          for (guint i = 0; i < meta->find (tag_id).count; i++) {
            g_string_append_printf (tag_value_gstr, "%" G_GINT32_FORMAT,
                meta->find (tag_id).data.i32[i]);
            if (i != meta->find (tag_id).count - 1)
              g_string_append(tag_value_gstr, ",");
          }
          g_string_append(tag_value_gstr, ">");
          tag_value = tag_value_gstr->str;
        }
      }
      break;
    case TYPE_FLOAT:
      *type = g_strdup ("Float");
      if (meta->exists (tag_id)) {
        if (meta->find (tag_id).count == 1) {
          gfloat value = meta->find (tag_id).data.f[0];
          tag_value = g_strdup_printf ("%f", value);
        } else {
          tag_value_gstr = g_string_new ("<");
          for (guint i = 0; i < meta->find (tag_id).count; i++) {
            g_string_append_printf (tag_value_gstr, "%f",
                meta->find (tag_id).data.f[i]);
            if (i != meta->find (tag_id).count - 1)
              g_string_append(tag_value_gstr, ",");
          }
          g_string_append(tag_value_gstr, ">");
          tag_value = tag_value_gstr->str;
        }
      }
      break;
    case TYPE_INT64:
      *type = g_strdup ("Int64");
      if (meta->exists (tag_id)) {
        if (meta->find (tag_id).count == 1) {
          gint64 value = meta->find (tag_id).data.i64[0];
          tag_value = g_strdup_printf ("%" G_GINT64_FORMAT, value);
        } else {
          tag_value_gstr = g_string_new ("<");
          for (guint i = 0; i < meta->find (tag_id).count; i++) {
            g_string_append_printf (tag_value_gstr, "%" G_GINT64_FORMAT,
                meta->find (tag_id).data.i64[i]);
            if (i != meta->find (tag_id).count - 1)
              g_string_append(tag_value_gstr, ",");
          }
          g_string_append(tag_value_gstr, ">");
          tag_value = tag_value_gstr->str;
        }
      }
      break;
    case TYPE_DOUBLE:
      *type = g_strdup ("Double");
      if (meta->exists (tag_id)) {
        if (meta->find (tag_id).count == 1) {
          gdouble value = meta->find (tag_id).data.d[0];
          tag_value = g_strdup_printf ("%lf", value);
        } else {
          tag_value_gstr = g_string_new ("<");
          for (guint i = 0; i < meta->find (tag_id).count; i++) {
            g_string_append_printf (tag_value_gstr, "%lf",
                meta->find (tag_id).data.d[i]);
            if (i != meta->find (tag_id).count - 1)
              g_string_append(tag_value_gstr, ",");
          }
          g_string_append(tag_value_gstr, ">");
          tag_value = tag_value_gstr->str;
        }
      }
      break;
    case TYPE_RATIONAL:
      *type = g_strdup ("Fraction");
      if (meta->exists (tag_id)) {
        gint32 value_num = meta->find (tag_id).data.r[0].numerator;
        gint32 value_den = meta->find (tag_id).data.r[0].denominator;
        tag_value = g_strdup_printf ("%" G_GINT32_FORMAT "/%" G_GINT32_FORMAT,
            value_num, value_den);
      }
      break;
    default:
      *type = NULL;
      g_print ("Invalid type\n");
      break;
  }

  if (!meta->exists (tag_id)) {
    tag_value = g_strdup ("null");

    if (*type == NULL) {
      g_print ("Tag cannot be got from name, and doesn't exist in the meta.\n");
      *type = g_strdup ("null");
    } else {
      g_print ("Tag can be got from name, but doesn't exist in the meta.\n");
    }
  }

  return tag_value;
}

static gint
set_tag (GstAppContext * appctx, const gchar * section_name,
    const gchar * tag_name, gchar * new_value, gchar * chosen_index,
    gboolean newinsert)
{
  GstElement *camsrc = auto_select_qmmf_element_from_pipeline (appctx,
      chosen_index);
  ::camera::CameraMetadata *meta = nullptr;
  status_t status = -1;
  guint32 tag_id = 0;
  gint tag_type = -1;

  if (NULL == camsrc || NULL == new_value) {
    g_printerr ("ERROR: camsrc or input is NULL\n");
    goto free;
  }

  g_object_get (G_OBJECT (camsrc), "video-metadata", &meta, NULL);

  if ((tag_type =
      find_tag_by_name (section_name, tag_name, meta, &tag_id)) == -1)
    goto free;

  switch (tag_type) {
    case TYPE_BYTE: {
      if (meta->find (tag_id).count == 1 || newinsert) {
        gchar *endptr;
        const guint8 tag_value = g_ascii_strtoull ((const gchar *) new_value,
            &endptr, 0);

        if (*endptr == '\0' && new_value != endptr)
          status = meta->update (tag_id, &tag_value, 1);
        else
          g_print ("Invalid input!\n");
      } else {
        guint count = (guint) (meta->find (tag_id).count);
        guint8 *result = g_new0 (guint8, count);
        gchar *endptr, *trimmed;
        gchar **split_input;

        if (strlen (new_value) < count * 2 + 1) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          break;
        }

        trimmed = g_strndup (new_value + 1, strlen (new_value) - 2);
        split_input = g_strsplit (trimmed, ",", -1);
        if (g_strv_length (split_input) != count) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          g_strfreev (split_input);
          break;
        }

        for (guint i = 0; i < count; i++) {
          g_strstrip (split_input[i]);
          result[i] = g_ascii_strtoll ((const gchar *) split_input[i], &endptr, 0);

          if (!(*endptr == '\0' && split_input[i] != endptr)) {
            g_print ("Invalid input!\n");
            g_strfreev (split_input);
            break;
          }
        }
        status = meta->update (tag_id, result, count);
        g_strfreev (split_input);
      }

      break;
    }
    case TYPE_INT32: {
      if (meta->find (tag_id).count == 1 || newinsert) {
        gchar *endptr;
        const gint32 tag_value = g_ascii_strtoll ((const gchar *) new_value,
            &endptr, 0);

        if (*endptr == '\0' && new_value != endptr)
          status = meta->update (tag_id, &tag_value, 1);
        else
          g_print ("Invalid input!\n");
      } else {
        guint count = (guint) (meta->find (tag_id).count);
        gint32 *result = g_new0 (gint32, count);
        gchar *endptr, *trimmed;
        gchar **split_input;

        if (strlen (new_value) < count * 2 + 1) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          break;
        }

        trimmed = g_strndup (new_value + 1, strlen (new_value) - 2);
        split_input = g_strsplit (trimmed, ",", -1);
        if (g_strv_length (split_input) != count) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          g_strfreev (split_input);
          break;
        }

        for (guint i = 0; i < count; i++) {
          g_strstrip (split_input[i]);
          result[i] = g_ascii_strtoll ((const gchar *) split_input[i], &endptr, 0);

          if (!(*endptr == '\0' && split_input[i] != endptr)) {
            g_print ("Invalid input!\n");
            g_strfreev (split_input);
            break;
          }
        }
        status = meta->update (tag_id, result, count);
        g_strfreev (split_input);
      }

      break;
    }
    case TYPE_FLOAT: {
      if (meta->find (tag_id).count == 1 || newinsert) {
        gchar *endptr;
        const gfloat tag_value = g_ascii_strtod ((const gchar *) new_value,
            &endptr);

        if (*endptr == '\0' && new_value != endptr)
          status = meta->update (tag_id, &tag_value, 1);
        else
          g_print ("Invalid input!\n");
      } else {
        guint count = (guint) (meta->find (tag_id).count);
        gfloat *result = g_new0 (gfloat, count);
        gchar *endptr, *trimmed;
        gchar **split_input;

        if (strlen (new_value) < count * 2 + 1) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          break;
        }

        trimmed = g_strndup (new_value + 1, strlen (new_value) - 2);
        split_input = g_strsplit (trimmed, ",", -1);
        if (g_strv_length (split_input) != count) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          g_strfreev (split_input);
          break;
        }

        for (guint i = 0; i < count; i++) {
          g_strstrip (split_input[i]);
          result[i] = g_ascii_strtoll ((const gchar *) split_input[i], &endptr, 0);

          if (!(*endptr == '\0' && split_input[i] != endptr)) {
            g_print ("Invalid input!\n");
            g_strfreev (split_input);
            break;
          }
        }
        status = meta->update (tag_id, result, count);
        g_strfreev (split_input);
      }

      break;
    }
    case TYPE_INT64: {
      if (meta->find (tag_id).count == 1 || newinsert) {
        gchar *endptr;
        const gint64 tag_value = g_ascii_strtoll ((const gchar *) new_value,
            &endptr, 0);

        if (*endptr == '\0' && new_value != endptr)
          status = meta->update (tag_id, &tag_value, 1);
        else
          g_print ("Invalid input!\n");
      } else {
        guint count = (guint) (meta->find (tag_id).count);
        gint64 *result = g_new0 (gint64, count);
        gchar *endptr, *trimmed;
        gchar **split_input;

        if (strlen (new_value) < count * 2 + 1) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          break;
        }

        trimmed = g_strndup (new_value + 1, strlen (new_value) - 2);
        split_input = g_strsplit (trimmed, ",", -1);
        if (g_strv_length (split_input) != count) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          g_strfreev (split_input);
          break;
        }

        for (guint i = 0; i < count; i++) {
          g_strstrip (split_input[i]);
          result[i] = g_ascii_strtoll ((const gchar *) split_input[i], &endptr, 0);

          if (!(*endptr == '\0' && split_input[i] != endptr)) {
            g_print ("Invalid input!\n");
            g_strfreev (split_input);
            break;
          }
        }
        status = meta->update (tag_id, result, count);
        g_strfreev (split_input);
      }

      break;
    }
    case TYPE_DOUBLE: {
      if (meta->find (tag_id).count == 1 || newinsert) {
        gchar *endptr;
        const gdouble tag_value = g_ascii_strtod ((const gchar *) new_value,
            &endptr);

        if (*endptr == '\0' && new_value != endptr)
          status = meta->update (tag_id, &tag_value, 1);
        else
          g_print ("Invalid input!\n");
      } else {
        guint count = (guint) (meta->find (tag_id).count);
        gdouble *result = g_new0 (gdouble, count);
        gchar *endptr, *trimmed;
        gchar **split_input;

        if (strlen (new_value) < count * 2 + 1) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          break;
        }

        trimmed = g_strndup (new_value + 1, strlen (new_value) - 2);
        split_input = g_strsplit (trimmed, ",", -1);
        if (g_strv_length (split_input) != count) {
          g_printerr ("Invalid input. Use format: '<num0,num1,...>' (without quotes)\n");
          g_strfreev (split_input);
          break;
        }

        for (guint i = 0; i < count; i++) {
          g_strstrip (split_input[i]);
          result[i] = g_ascii_strtoll ((const gchar *) split_input[i], &endptr, 0);

          if (!(*endptr == '\0' && split_input[i] != endptr)) {
            g_print ("Invalid input!\n");
            g_strfreev (split_input);
            break;
          }
        }
        status = meta->update (tag_id, result, count);
        g_strfreev (split_input);
      }

      break;
    }
    case TYPE_RATIONAL: {
      gchar *endptr1, *endptr2;
      gint32 tag_value_num, tag_value_den;
      gchar **split_input = g_strsplit (new_value, "/", -1);

      if (g_strv_length (split_input) != 2) {
        g_print ("Invalid input. Use the format: 'num/denom' (without quotes)\n");
        g_strfreev (split_input);
        break;
      }

      g_strstrip (split_input[0]);
      g_strstrip (split_input[1]);

      tag_value_num = g_ascii_strtoll ((const gchar *) split_input[0],
          &endptr1, 0);
      tag_value_den = g_ascii_strtoll ((const gchar *) split_input[1],
          &endptr2, 0);

      if (*endptr1 == '\0' && split_input[0] != endptr1
          && *endptr2 == '\0' && split_input[1] != endptr2) {
        camera_metadata_rational_t tag_value;

        tag_value.numerator = tag_value_num;
        tag_value.denominator = tag_value_den;

        status = meta->update (tag_id,
            (const camera_metadata_rational_t*) &tag_value, 1);
      } else {
        g_print ("Invalid input!\n");
        g_strfreev (split_input);

        break;
      }

      g_strfreev (split_input);
      break;
    }
    default:
      g_print ("Invalid type!\n");
      break;
  }

  if (status == 0) {
    g_object_set (G_OBJECT (camsrc), "video-metadata", meta, NULL);
    g_print ("The tag is set successfully.\n");
  } else {
    g_printerr ("ERROR: Couldn't set the value\n");
  }

free:
  if (meta != NULL) {
    delete meta;
    meta = NULL;
  }
  gst_object_unref (camsrc);

  return 0;
}

static gint
collect_tags (GstElement * pipeline, const gchar * section_name,
    const gchar * tag_name, gchar * new_value, ::camera::CameraMetadata * meta,
    gint tag_type, guint32 tag_id)
{
  status_t status = -1;

  switch (tag_type) {
    case TYPE_BYTE: {
      gchar *endptr;
      const guint8 tag_value = g_ascii_strtoull ((const gchar *) new_value,
          &endptr, 0);

      g_print ("tag_value = %u\n", tag_value);

      if (*endptr == '\0' && new_value != endptr)
        status = meta->update (tag_id, &tag_value, 1);
      else
        g_print ("Invalid input!\n");

      break;
    }
    case TYPE_INT32: {
      gchar *endptr;
      const gint32 tag_value = g_ascii_strtoll ((const gchar *) new_value,
          &endptr, 0);

      g_print ("tag_value = %d\n", tag_value);

      if (*endptr == '\0' && new_value != endptr)
        status = meta->update (tag_id, &tag_value, 1);
      else
        g_print ("Invalid input!\n");

      break;
    }
    case TYPE_FLOAT: {
      gchar *endptr;
      const gfloat tag_value = g_ascii_strtod ((const gchar *) new_value,
          &endptr);

      g_print ("tag_value = %f\n", tag_value);

      if (*endptr == '\0' && new_value != endptr)
        status = meta->update (tag_id, &tag_value, 1);
      else
        g_print ("Invalid input!\n");

      break;
    }
    case TYPE_INT64: {
      gchar *endptr;
      const gint64 tag_value = g_ascii_strtoll ((const gchar *) new_value,
          &endptr, 0);

      g_print ("tag_value = %ld\n", tag_value);

      if (*endptr == '\0' && new_value != endptr)
        status = meta->update (tag_id, &tag_value, 1);
      else
        g_print ("Invalid input!\n");

      break;
    }
    case TYPE_DOUBLE: {
      gchar *endptr;
      const gdouble tag_value = g_ascii_strtod ((const gchar *) new_value,
          &endptr);

      g_print ("tag_value = %lf\n", tag_value);

      if (*endptr == '\0' && new_value != endptr)
        status = meta->update (tag_id, &tag_value, 1);
      else
        g_print ("Invalid input!\n");

      break;
    }
    case TYPE_RATIONAL: {
      gchar *endptr1, *endptr2;
      gint32 tag_value_num, tag_value_den;
      gchar **split_input = g_strsplit (new_value, "/", -1);

      if (g_strv_length (split_input) != 2) {
        g_print ("Invalid input. Use the format: 'num/denom' (without quotes)\n");
        g_strfreev (split_input);
        break;
      }

      g_strstrip (split_input[0]);
      g_strstrip (split_input[1]);

      tag_value_num = g_ascii_strtoll ((const gchar *) split_input[0],
          &endptr1, 0);
      tag_value_den = g_ascii_strtoll ((const gchar *) split_input[1],
          &endptr2, 0);

      g_print ("tag_value_num = %d\n", tag_value_num);
      g_print ("tag_value_den = %d\n", tag_value_den);

      if (*endptr1 == '\0' && split_input[0] != endptr1
          && *endptr2 == '\0' && split_input[1] != endptr2) {
        camera_metadata_rational_t tag_value;

        tag_value.numerator = tag_value_num;
        tag_value.denominator = tag_value_den;

        status = meta->update (tag_id,
            (const camera_metadata_rational_t*) &tag_value, 1);
      } else {
        g_print ("Invalid input!\n");
        g_strfreev (split_input);

        break;
      }

      g_strfreev (split_input);
      break;
    }
    default:
      g_print ("Invalid type!\n");
      break;
  }

  if (status == 0) {
    g_print ("The tag is collected successfully.\n");
  } else {
    g_printerr ("ERROR: Couldn't collect the value\n");
  }

free:

  return 0;
}

static gboolean
apply_tags (GstAppContext * appctx, ::camera::CameraMetadata * meta_collect)
{
  g_print ("Setting session-metadata in which qtiqmmfsrc:\n");

  gchar * chosen_index = NULL;

  GstElement *camsrc = select_element_from_pipeline (appctx,
      "qtiqmmfsrc", &chosen_index);

  if (NULL == camsrc)
    return FALSE;

  g_object_set (G_OBJECT (camsrc), "session-metadata", meta_collect, NULL);

  g_print ("Setting session-metadata is done.\n");

  gst_object_unref (camsrc);
  if (meta_collect != NULL) {
    // CameraMetadata::clear() will free_camera_metadata(mBuffer)
    // and mBuffer = NULL.
    meta_collect->clear ();
  }

  return TRUE;
}

static void
print_vendor_tags (::camera::CameraMetadata * meta, FILE * file)
{
  gchar *header = NULL;
  const std::shared_ptr<::camera::VendorTagDescriptor> vtags =
      ::camera::VendorTagDescriptor::getGlobalVendorTagDescriptor();

  if (vtags.get() == NULL) {
    GST_WARNING ("Failed to retrieve Global Vendor Tag Descriptor!");
    return;
  }

  header = g_new0 (gchar, MAX_SIZE);

  if (file != NULL) {
    g_snprintf (header, MAX_SIZE, "\n%.58s Vendor tags %.58s\n\n", DASH_LINE,
        DASH_LINE);
    fputs (header, file);

    g_snprintf (header, MAX_SIZE, "%.22s SECTION %.22s %.4s %.18s "
        "TAG %.18s %.4s %.8s VALUE %.8s\n", DASH_LINE, DASH_LINE, SPACE,
        DASH_LINE, DASH_LINE, SPACE, DASH_LINE, DASH_LINE);
    fputs (header, file);
  } else {
    g_print ("\n%.53s Vendor tags %.54s\n\n", DASH_LINE, DASH_LINE);
    g_print ("%.3s TAG ID %.3s %.4s %.22s SECTION %.22s %.4s %.18s TAG %.18s\n",
        DASH_LINE, DASH_LINE, SPACE, DASH_LINE, DASH_LINE, SPACE, DASH_LINE,
        DASH_LINE);
  }

  {
    gchar *type = NULL, *value = NULL;
    gchar *line = NULL;
    gint padding = 0;

    gint vtagCount = vtags->getTagCount ();
    guint *vtagsId = g_new0 (guint, vtagCount);
    vtags->getTagArray (vtagsId);

    for (size_t i = 0; i < vtagCount; i++) {
      if (!meta->exists (vtagsId[i]))
        continue;

      const gchar *section_name = vtags->getSectionName (vtagsId[i]);
      const gchar *tag_name = vtags->getTagName (vtagsId[i]);
      if (section_name == NULL || tag_name == NULL)
        continue;

      if (file == NULL) {
        // List all tags on console.
        g_print ("%-14u %.4s %-53s %.4s %-41s\n", vtagsId[i], SPACE,
            section_name, SPACE, tag_name);

        continue;
      }

      // Dump all tags in a file.
      value = get_tag (section_name, tag_name, meta, &type);
      padding = 10 - ceil (strlen (value)/2);

      line = g_strdup_printf ("%-53s %.4s %-41s %.4s %.*s%s\n",
          section_name, SPACE, tag_name, SPACE, padding, SPACE, value);
      fputs (line, file);
      g_free (line);

      g_free (type);
      g_free (value);
    }

    g_free (vtagsId);
  }

  if (file != NULL) {
    g_snprintf (header, MAX_SIZE, "\n%s%.59s\n", DASH_LINE, DASH_LINE);
    fputs (header, file);
  } else {
    g_print ("\n%s%.50s\n\n", DASH_LINE, DASH_LINE);
  }

  g_free (header);
}

static void
print_android_tags (::camera::CameraMetadata * meta, FILE * file)
{
  gchar *header = g_new0 (gchar, MAX_SIZE);

  if (file != NULL) {
    g_snprintf (header, MAX_SIZE, "\n%.41s Android tags %.40s\n\n",
        DASH_LINE, DASH_LINE);
    fputs (header, file);

    g_snprintf (header, MAX_SIZE, "%.8s SECTION %.8s %.4s %.15s "
        "TAG %.15s %.4s %.8s VALUE %.8s\n", DASH_LINE, DASH_LINE, SPACE,
        DASH_LINE, DASH_LINE, SPACE, DASH_LINE, DASH_LINE);
    fputs (header, file);
  } else {
    g_print ("\n%.36s Android tags %.36s\n\n", DASH_LINE, DASH_LINE);
    g_print ("%.3s TAG ID %.3s %.4s %.8s SECTION %.8s %.4s %.15s TAG %.15s\n",
        DASH_LINE, DASH_LINE, SPACE, DASH_LINE, DASH_LINE, SPACE, DASH_LINE,
        DASH_LINE);
  }

  {
    gchar* value = NULL, *type = NULL;
    gchar *line = NULL;
    gint padding = 0;

    for (size_t section = 0; section < ANDROID_SECTION_COUNT; section++) {
      guint start = camera_metadata_section_bounds[section][0];
      guint end = camera_metadata_section_bounds[section][1];

      const gchar *section_name = get_camera_metadata_section_name (start);

      for (size_t i = start; i < end; i++) {
        if (!meta->exists (i))
          continue;

        const gchar *tag_name = get_camera_metadata_tag_name (i);
        if (section_name == NULL || tag_name == NULL)
          continue;

        if (file == NULL) {
          // List all tags on console.
          g_print ("%-14ld %.4s %-25s %.4s %-35s\n", i, SPACE, section_name,
              SPACE, tag_name);

          continue;
        }

        // Dump all tags in a file.
        value = get_tag (section_name, tag_name, meta, &type);
        padding = 10 - ceil (strlen (value)/2);

        line = g_strdup_printf ("%-25s %.4s %-35s %.4s %.*s%s\n",
            section_name, SPACE, tag_name, SPACE, padding, SPACE, value);
        fputs (line, file);
        g_free (line);

        g_free (type);
        g_free (value);
      }
    }
  }

  if (file != NULL) {
    g_snprintf (header, MAX_SIZE, "\n%s%.25s\n\n\n", DASH_LINE, DASH_LINE);
    fputs (header, file);
  } else {
    g_print ("\n%s%.16s\n\n", DASH_LINE, DASH_LINE);
  }

  g_free (header);
}

static void
result_metadata (GstElement * element, gpointer metadata, gpointer userdata)
{
  ::camera::CameraMetadata *meta =
      static_cast<::camera::CameraMetadata*> (metadata);
  FILE* file = (FILE*) userdata;

  print_android_tags (meta, file);
  print_vendor_tags (meta, file);
  fputs ("\n\n\n\n\n", file);
}

static void
urgent_metadata (GstElement * element, gpointer metadata, gpointer userdata)
{
  ::camera::CameraMetadata *meta =
      static_cast<::camera::CameraMetadata*> (metadata);
  FILE* file = (FILE*) userdata;

  print_android_tags (meta, file);
  print_vendor_tags (meta, file);
  fputs ("\n\n\n\n\n", file);
}

static void
list_all_tags (::camera::CameraMetadata * meta)
{
  g_print ("\nNumber of entries : %ld\n", meta->entryCount());

  print_android_tags (meta, NULL);
  print_vendor_tags (meta, NULL);
}

static void
dump_all_tags (::camera::CameraMetadata * meta, gchar * prop)
{
  FILE *file = NULL;
  gchar *header = NULL;
  static gint sno = 1;

  gchar *filename = g_strdup_printf ("/data/misc/qmmf/all_tags_%d.txt", sno++);

  if ((file = fopen (filename, "w")) == NULL) {
    g_printerr ("ERROR: Failed to open file for writing\n");
    g_free (filename);
    return;
  }

  header = g_strdup_printf ("%.57s %s %.57s\n\n", DASH_LINE, prop,
      DASH_LINE);
  fputs (header, file);
  g_free (header);

  print_android_tags (meta, file);
  print_vendor_tags (meta, file);
  fclose (file);

  g_print ("\nValues of all tags saved to %s successfully.\n", filename);
  g_free (filename);
}

static void
dump_custom_tags (::camera::CameraMetadata * meta,
    gchar * file_path, gchar * prop)
{
  FILE *configfp = NULL, *outputfp = NULL;
  gchar *section = NULL, *tag = NULL, *type = NULL, *value = NULL;
  gchar *configline = NULL, *outputline = NULL, *header = NULL, *filename = NULL;
  static gint sno = 1;
  gint padding = 0;

  if ((configfp = fopen (file_path, "r")) == NULL) {
    g_printerr ("ERROR: Failed to open config file.\n");
    return;
  }

  filename = g_strdup_printf ("/data/misc/qmmf/custom_tags_%d.txt", sno++);
  if ((outputfp = fopen (filename, "w")) == NULL) {
    g_printerr ("ERROR: Failed to open file for writing.\n");
    g_free (filename);
    return;
  }

  header = g_new0 (gchar, MAX_SIZE);
  configline = g_new0 (gchar, MAX_SIZE);

  g_snprintf (header, MAX_SIZE, "%.57s %s %.57s\n\n", DASH_LINE, prop,
      DASH_LINE);
  fputs (header, outputfp);

  g_snprintf (header, MAX_SIZE, "LINE NO.%.4s %.22s SECTION %.22s %.4s" \
      "%.15s TAG %.15s %.4s %.5s VALUE %.5s\n", SPACE, DASH_LINE, DASH_LINE,
      SPACE, DASH_LINE, DASH_LINE, SPACE, DASH_LINE, DASH_LINE);
  fputs (header, outputfp);
  g_free (header);

  int i = 1;
  while (fgets (configline, MAX_SIZE, configfp) != NULL) {
    g_print ("Line %d : \n   ", i);
    g_free (outputline);
    outputline = g_strdup_printf ("%-8d%.4s %-53s%.4s %-35s %.4s %.7s%s\n",
        i, SPACE, "INVALID", SPACE, "INVALID", SPACE, SPACE, "N/A");

    if (!validate_input_tag (configline, &section, &tag))
      goto put;

    if ((value = get_tag (section, tag, meta, &type)) == NULL)
      goto free_and_put;

    padding = 8 - ceil (strlen (value)/2);
    g_free (outputline);
    outputline = g_strdup_printf ("%-8d%.4s %-53s%.4s %-35s %.4s %.*s%s\n",
        i, SPACE, section, SPACE, tag, SPACE, padding, SPACE, value);

    if (!g_str_equal (value, "null"))
      g_print ("Printed successfully.\n");

    g_free (value);
    g_free (type);

free_and_put:
    g_free (section);
    g_free (tag);
put:
    fputs (outputline, outputfp);
    i++;
  }

  fclose (outputfp);
  fclose (configfp);

  g_print ("\nValues of tags in the config file saved to %s successfully.\n",
      filename);

  g_free (outputline);
  g_free (configline);
  g_free (filename);
}

static void
print_metadata_menu (gchar * prop)
{
  gint spaces = (strlen (prop) > 14 ? 67 : 66);

  g_print ("\n%.25s %s %.25s\n", DASH_LINE, prop, DASH_LINE);

  // session-metadata doesn't have get-tag related function.
  if (!g_str_equal (prop, "session-metadata")) {
    g_print ("   (%d) %-25s\n", LIST_ALL_TAGS, "List all available tags");
    g_print ("   (%d) %-25s\n", DUMP_ALL_TAGS,
        "Dump all tags values in a file");
    g_print ("   (%d) %-25s\n", DUMP_CUSTOM_TAGS,
        "Dump custom tags values in a file");
    g_print ("   (%d) %-25s\n", GET_TAG, "Get a tag");
  }

  if (g_str_equal (prop, "video-metadata"))
    g_print ("   (%d) %-25s\n", SET_TAG, "Set a tag");

  if (g_str_equal (prop, "session-metadata")) {
    g_print ("   (%d) %-25s\n", COLLECT_TAGS, "Collect tags");
    g_print ("   (%d) %-25s\n", APPLY_TAGS, "Apply tags");
  }

  g_print ("%.*s\n", spaces, DASH_LINE);
  g_print ("   (%s) %-25s\n", MENU_BACK_OPTION, "Back");
  g_print ("\nChoose an option: ");
}

static void
print_metadata_menu_for_capture (gchar * prop)
{
  gint spaces = (strlen (prop) > 14 ? 67 : 66);

  g_print ("\n%.25s %s %.25s\n", DASH_LINE, prop, DASH_LINE);

  g_print ("   (%d) %-25s\n", LIST_ALL_TAGS, "List all available tags");
  g_print ("   (%d) %-25s\n", DUMP_ALL_TAGS, "Dump all tags values in a file");
  g_print ("   (%d) %-25s\n", DUMP_CUSTOM_TAGS,
      "Dump custom tags values in a file");
  g_print ("   (%d) %-25s\n", GET_TAG, "Get a tag");
  g_print ("   (%d) %-25s\n", SET_TAG, "Set a tag");
  g_print ("   (%d) %-25s\n", CAPTURE_TAG, "Capture with metadata settings");

  g_print ("%.*s\n", spaces, DASH_LINE);
  g_print ("   (%s) %-25s\n", MENU_BACK_OPTION, "Back");
  g_print ("\nChoose an option: ");
}

static void
print_menu ()
{
  g_print ("\n%.25s MENU %.25s\n", DASH_LINE, DASH_LINE);
  g_print ("   (%d) %-25s\n", VIDEO_METADATA_OPTION, "video-metadata");
  g_print ("   (%d) %-25s\n", IMAGE_METADATA_OPTION, "image-metadata");
  g_print ("   (%d) %-25s\n", STATIC_METADATA_OPTION, "static-metadata");
  g_print ("   (%d) %-25s\n", SESSION_METADATA_OPTION, "session-metadata");

  g_print ("%.56s\n", DASH_LINE);
  g_print ("   (%s) %-25s\n", QUIT_OPTION, "Quit");
  g_print ("\nChoose an option: ");
}

static void
print_menu_for_capture ()
{
  g_print ("\n%.25s MENU %.25s\n", DASH_LINE, DASH_LINE);
  g_print ("   (%d) %-25s\n", VIDEO_METADATA_OPTION, "video-metadata");

  g_print ("%.56s\n", DASH_LINE);
  g_print ("   (%s) %-25s\n", QUIT_OPTION, "Quit");
  g_print ("\nChoose an option: ");
}

static gboolean
handle_tag_menu (GstAppContext * appctx, gchar * prop,
    GstMetadataMenuOption option, gchar * chosen_index)
{
  gchar *str = NULL;
  gchar *section = NULL, *tag = NULL, *type = NULL, *value = NULL;
  gboolean active = TRUE, newinsert = FALSE;

  ::camera::CameraMetadata *meta = nullptr;
  GstElement *camsrc = NULL;

  while (TRUE) {
    g_print ("Enter section name and tag name separated by space " \
        "without quotes (e.g. section_name tag_name) : ");

    if (!wait_stdin_message (appctx->messages, &str))
      return FALSE;

    // If Enter is pressed, return to metadata menu.
    if (g_str_equal (str, "\n"))
      goto exit;

    if (!validate_input_tag (str, &section, &tag))
      continue;

    camsrc = auto_select_qmmf_element_from_pipeline (appctx, chosen_index);
    if (NULL == camsrc) {
      g_printerr ("ERROR: camsrc is NULL\n");
      goto exit;
    }

    g_object_get (G_OBJECT (camsrc), prop, &meta, NULL);
    gst_object_unref (camsrc);

    if (meta == NULL) {
      g_printerr ("ERROR: Meta not found\n");
      goto exit;
    }

    value = get_tag (section, tag, meta, &type);
    g_print ("Current value = %s\n", value);

    // Delete metadata after being used.
    if (meta != NULL) {
      delete meta;
      meta = NULL;
    }

    if (value == NULL) {
      g_free (section);
      g_free (tag);
      continue;
    }

    if (option == SET_TAG) {
      g_print ("Type: %s\n", type);

      if (g_strcmp0(value, "null") == 0 && g_strcmp0(type, "null") != 0) {
        newinsert = TRUE;
        g_print ("Array length of this tag can't be got. Input a single value.");
      } else {
        newinsert = FALSE;
      }

      g_print ("Enter the new value: ");

      if (!wait_stdin_message (appctx->messages, &str))
        return FALSE;

      if (!g_str_equal (str, "\n"))
        set_tag (appctx, section, tag, str, chosen_index, newinsert);
    }
    g_free (section);
    g_free (tag);
    g_free (value);
    g_free (type);
  }

exit:
  g_free (str);
  return active;
}

static void
get_object_properties (GObject * object, GstState state, guint * index,
    GstStructure * props, GString * options)
{
  GParamSpec **propspecs;
  guint i = 0, nprops = 0;

  propspecs = g_object_class_list_properties (
      G_OBJECT_GET_CLASS (object), &nprops);

  for (i = 0; i < nprops; i++) {
    GParamSpec *param = propspecs[i];
    gchar *field = NULL, *property = NULL;
    const gchar *name = NULL;

    // List only the properties that are mutable in current state.
    if (!GST_PROPERTY_IS_MUTABLE_IN_CURRENT_STATE (param, state))
      continue;

    name = g_param_spec_get_name (param);

    field = g_strdup_printf ("%u", (*index));
    property = !GST_IS_PAD (object) ? g_strdup (name) :
        g_strdup_printf ("%s::%s", GST_PAD_NAME (object), name);

    gst_structure_set (props, field, G_TYPE_STRING, property, NULL);

    g_string_append_printf (options, "   (%2u) %-25s: %s\n", (*index),
        name, g_param_spec_get_blurb (param));

    g_free (property);
    g_free (field);

    // Increment the index for the next option.
    (*index)++;
  }

  return;
}

static void
get_object_signals (GObject * object, guint * index, GstStructure * signals,
    GString * options, GstSignalFilterFunc filter)
{
  GType type;

  for (type = G_OBJECT_TYPE (object); type; type = g_type_parent (type)) {
    guint i = 0, n = 0, *signal_ids = NULL, n_signals = 0;
    gchar *field = NULL;

    if (type == GST_TYPE_ELEMENT || type == GST_TYPE_OBJECT)
      break;

    // Ignore GstBin elements.
    if (type == GST_TYPE_BIN && G_OBJECT_TYPE (object) != GST_TYPE_BIN)
      continue;

    // Lists the signals that this element type has.
    signal_ids = g_signal_list_ids (type, &n_signals);

    // Go over each signal and query additional information.
    for (i = 0; i < n_signals; i++) {
      GSignalQuery query = {};

      g_signal_query (signal_ids[i], &query);

      if ((query.signal_flags & G_SIGNAL_ACTION) &&
          (filter == NULL || filter (&query))) {
        field = g_strdup_printf ("%u", (*index));
        gst_structure_set (signals, field, G_TYPE_UINT,
            query.signal_id, NULL);

        g_clear_pointer (&field, g_free);

        g_string_append_printf (options, "   (%2u) %-25s: %s (%s* object",
            (*index), query.signal_name, g_type_name (query.return_type),
            g_type_name (type));

        for (n = 0; n < query.n_params; n++) {
          GType ptype = query.param_types[n];
          gboolean asterisk = g_type_is_pointer (ptype);

          g_string_append_printf (options, ", %s%s arg%d",
              g_type_name (ptype), asterisk ? "*" : "", n);
        }

        g_string_append_printf (options, ")\n");

        // Increment the index for the next option.
        (*index)++;
      }
    }

    // Free the allocated resources for the next iteration.
    g_free (signal_ids);
    signal_ids = NULL;
  }

  return;
}

static void
print_element_options (GstElement * element, GstStructure * props,
    GstStructure * signals, gboolean is_capture)
{
  GString *options = g_string_new (NULL);
  GstState state = GST_STATE_VOID_PENDING;
  guint index = 0;

  APPEND_MENU_HEADER (options);

  if (!is_capture) {
    // Get the current state of the element.
    gst_element_get_state (element, &state, NULL, 0);

    // Get the plugin element properties.
    APPEND_ELEMENT_PROPERTIES_SECTION (options);
    get_object_properties (G_OBJECT (element), state, &index, props, options);

    {
      GstIterator *it = NULL;
      gboolean done = FALSE;

      // Iterate over the element pads and check their properties.
      it = gst_element_iterate_pads (element);

      while (!done) {
        GValue item = G_VALUE_INIT;
        GObject *object = NULL;

        switch (gst_iterator_next (it, &item)) {
          case GST_ITERATOR_OK:
            object = G_OBJECT (g_value_get_object (&item));

            APPEND_PAD_PROPERTIES_SECTION (GST_PAD_NAME (object), options);
            get_object_properties (object, state, &index, props, options);

            g_value_reset (&item);
            break;
          case GST_ITERATOR_RESYNC:
            gst_iterator_resync (it);
            break;
          case GST_ITERATOR_ERROR:
          case GST_ITERATOR_DONE:
            done = TRUE;
            break;
        }
      }

      gst_iterator_free (it);
    }
  }

  // Get the plugin element signals.
  APPEND_ELEMENT_SIGNALS_SECTION (options);
  get_object_signals (G_OBJECT (element), &index, signals, options, NULL);

  APPEND_OTHER_OPTS_SECTION (options);
  g_string_append_printf (options, "   (%2s) %-25s: %s\n", MENU_BACK_OPTION,
      "Back", "Return to the previous menu");

  g_print ("%s", options->str);
  g_string_free (options, TRUE);
}

static void
append_enum_value_hints (GString * info, GType gtype)
{
  GEnumClass *enumklass = NULL;
  guint idx = 0;

  if (!G_TYPE_IS_ENUM (gtype))
    return;

  g_string_append_printf (info, "\nPossible enum values:\n");
  enumklass = G_ENUM_CLASS (g_type_class_ref (gtype));

  for (idx = 0; idx < enumklass->n_values; idx++) {
    GEnumValue *genum = &(enumklass->values[idx]);

    g_string_append_printf (info, "   (%d): %s - %s\n",
        genum->value, genum->value_nick, genum->value_name);
  }

  g_type_class_unref (enumklass);
}

static gboolean
gst_signal_menu (GstElement * element, GAsyncQueue * messages,
    const guint signal_id, GstCaptureModeOption capture_mode)
{
  GValue *arguments = NULL, value = G_VALUE_INIT;
  GSignalQuery query;
  gchar *input = NULL, *status = NULL;
  guint num = 0;
  ::camera::CameraMetadata *meta = nullptr;
  GPtrArray *metas = NULL;
  gboolean success = FALSE;
  gint imgtype = 0;
  const gchar *dynamic_str = NULL;
  guint n_images = 0;

  // Query the signal parameters.
  g_signal_query (signal_id, &query);

  // Allocate memory for the array if signal arguments.
  arguments = g_new0 (GValue, query.n_params + 1);

  // First signal argument is always the GsElement to which it belongs.
  g_value_init (&arguments[0], GST_TYPE_ELEMENT);
  g_value_set_object (&arguments[0], element);

  for (num = 0; num < query.n_params; num++) {
    GString *info = NULL;
    GType gtype = query.param_types[num];
    gboolean asterisk = g_type_is_pointer (gtype);

    // Initilaize the GValue container for current argument.
    g_value_init (&arguments[num + 1], gtype);

    // TODO Ignore arguments of type GPtrArray, for now.
    if (gtype == G_TYPE_PTR_ARRAY)
      continue;

    info = g_string_new (NULL);

    // Add additional information if the argument is enum.
    append_enum_value_hints (info, gtype);

    g_string_append_printf (info, "Enter '%s%s' value for arg%u: ",
        g_type_name (gtype), asterisk ? "*" : "", num);

    do {
      g_print ("%s", info->str);

      // If FALSE is returned termination signal has been issued.
      if (!wait_stdin_message (messages, &input))
        return FALSE;

      // Empty inputs are not acceptable, deserialization must be successful.
    } while (g_str_equal (input, "") ||
        !gst_value_deserialize (&arguments[num + 1], input));

    g_clear_pointer (&input, g_free);
    g_string_free (info, TRUE);
  }

  g_value_init (&value, query.return_type);

  // Used for capture image with metadata
  if (CAPTURE_WITH_META_OPTION == capture_mode) {
    g_object_get (G_OBJECT (element), "video-metadata", &meta, NULL);

    metas = g_ptr_array_new_full (0, gst_camera_metadata_release);

    imgtype = g_value_get_enum (&arguments[1]);
    n_images = g_value_get_uint (&arguments[2]);

    for (guint idx = 0; idx < n_images; idx++) {
      // Clone metadata for each image to avoid use-after-free
      ::camera::CameraMetadata *meta_copy = new ::camera::CameraMetadata(*meta);
      g_ptr_array_add (metas, (gpointer) meta_copy);
    }

    g_signal_emit_by_name (element, "capture-image", imgtype, n_images, metas,
        &success);

    // Clean up the original metadata
    delete meta;
    meta = nullptr;

    // Free the metadatas array as it's no longer needed.
    g_ptr_array_free (metas, TRUE);
  } else if (DYNAMIC_CAPTURE_WITH_META_OPTION == capture_mode) {
    g_object_get (G_OBJECT (element), "video-metadata", &meta, NULL);

    metas = g_ptr_array_new_full (0, gst_camera_metadata_release);

    imgtype = g_value_get_enum (&arguments[1]);
    dynamic_str = g_value_get_string (&arguments[2]);
    n_images = g_value_get_uint (&arguments[3]);

    guint n_group = std::count(dynamic_str, dynamic_str + std::strlen(dynamic_str), '<');
    for (guint idx = 0; idx < n_group * n_images; idx++) {
      // Clone metadata for each image to avoid use-after-free
      ::camera::CameraMetadata *meta_copy = new ::camera::CameraMetadata(*meta);
      g_ptr_array_add (metas, (gpointer) meta_copy);
    }

    g_signal_emit_by_name (element, "dynamic-capture-image", imgtype, dynamic_str,
        n_images, metas, &success);

    // Clean up the original metadata
    delete meta;
    meta = nullptr;

    // Free the metadatas array as it's no longer needed.
    g_ptr_array_free (metas, TRUE);
  } else {
    g_signal_emitv (arguments, signal_id, 0, &value);
  }

  for (num = 0; num < (query.n_params + 1); num++)
    g_value_reset (&arguments[num]);

  g_free (arguments);

  if (CAPTURE_WITH_META_OPTION == capture_mode)
    g_print ("\n Capture signal return value: %d\n", success);
  else if (DYNAMIC_CAPTURE_WITH_META_OPTION == capture_mode)
    g_print ("\n Dynamic capture signal return value: %d\n", success);
  else {
    status = gst_value_serialize (&value);

    g_print ("\n Signal return value: '%s'\n", status);
    g_free (status);
  }

  g_value_reset (&value);

  return TRUE;
}

static gboolean
capture_with_metadata (GstAppContext * appctx, gchar * prop,
    GstMetadataMenuOption option, gchar * chosen_index)
{
  GstElement *camsrc = auto_select_qmmf_element_from_pipeline (appctx,
      chosen_index);
  GstStructure *props = NULL, *signals = NULL;
  gchar *input = NULL;
  gboolean active = TRUE;

  if (NULL == camsrc) {
    g_printerr ("ERROR: camsrc is NULL\n");
    return FALSE;
  }

  props = gst_structure_new_empty ("properties");
  signals = gst_structure_new_empty ("signals");

  // Print signal only for choosen qtiqmmfsrc
  print_element_options (camsrc, props, signals, TRUE);

  g_print ("\n\nChoose an option inside qtiqmmfsrc signals: ");

  // If FALSE is returned termination signal has been issued.
  active = wait_stdin_message (appctx->messages, &input);

  if (active && gst_structure_has_field (signals, input)) {
    guint signal_id = 0;

    gst_structure_get_uint (signals, input, &signal_id);

    // Check if choosen signal is "capture-image"
    GSignalQuery query;
    g_signal_query (signal_id, &query);
    active = gst_signal_menu (camsrc, appctx->messages, signal_id,
        (query.signal_name &&
        g_strcmp0 (query.signal_name, "capture-image") == 0 ?
        CAPTURE_WITH_META_OPTION : DYNAMIC_CAPTURE_WITH_META_OPTION));
  } else if (active) {
    g_print ("Invalid option: '%s'\n", input);
  }

  g_free (input);

  gst_structure_free (props);
  gst_structure_free (signals);
  gst_object_unref (camsrc);

  return active;
}

static gboolean
collect_tags_menu_sessionmetadata (GstAppContext * appctx, gchar * prop,
    ::camera::CameraMetadata * meta_collect)
{
  gchar *str = NULL;
  gchar *section = NULL, *tag = NULL, *type = NULL, *value = NULL;
  gint tag_type = -1;
  guint32 tag_id = 0;
  gboolean active = TRUE;

  ::camera::CameraMetadata meta;

  while (TRUE) {
    g_print ("Enter section name and tag name separated by space " \
        "without quotes (e.g. section_name tag_name) : ");

    if (!wait_stdin_message (appctx->messages, &str))
      return FALSE;

    // If Enter is pressed, return to metadata menu.
    if (g_str_equal (str, "\n"))
      goto exit;

    if (!validate_input_tag (str, &section, &tag))
      continue;

    tag_type = get_tag_typechar (section, tag, &meta, &type, &tag_id);
    if (-1 == tag_type) {
      g_printerr ("No Target Type in metadata.\n");
      goto exit;
    }
    g_print ("Target Type in session-metadata: %s\n", type);
    g_print ("Enter the new value: ");

    if (!wait_stdin_message (appctx->messages, &str))
      return FALSE;

    if (!g_str_equal (str, "\n"))
      collect_tags (appctx->pipeline, section, tag, str,
          meta_collect, tag_type, tag_id);

    g_free (section);
    g_free (tag);
    g_free (value);
  }

exit:
  g_free (str);
  return active;
}

static gboolean
handle_metadata_menu (GstAppContext * appctx,
    gchar ** prop, ::camera::CameraMetadata *meta_collect)
{
  ::camera::CameraMetadata *meta = nullptr;
  GstElement *camsrc = NULL;
  gchar *str = NULL, *endptr = NULL;
  gboolean active = TRUE;
  gint input = 0;
  gchar *chosen_index = NULL;

  print_metadata_menu (*prop);

  if (!wait_stdin_message (appctx->messages, &str))
    return FALSE;

  if (g_str_equal (str, MENU_BACK_OPTION)) {
    *prop = NULL;
    goto exit;
  }

  if (!g_str_equal (*prop, "session-metadata")) {
    camsrc = select_element_from_pipeline (appctx, "qtiqmmfsrc", &chosen_index);
    if (NULL == camsrc) {
      g_printerr ("ERROR: camsrc is NULL\n");
      goto exit;
    }

    g_object_get (G_OBJECT (camsrc), *prop, &meta, NULL);
    gst_object_unref (camsrc);

    if (meta == NULL) {
      g_printerr ("ERROR: Meta not found\n");
      goto exit;
    }
  }

  input = g_ascii_strtoll ((const gchar *) str, &endptr, 0);

  if (!g_str_equal (*prop, "session-metadata")) {
    switch (input) {
      case LIST_ALL_TAGS:
        list_all_tags (meta);
        break;
      case DUMP_ALL_TAGS:
        dump_all_tags (meta, *prop);
        break;
      case DUMP_CUSTOM_TAGS:
        g_print ("Enter full path of config file (or press Enter to return): ");
        if (!wait_stdin_message (appctx->messages, &str)) {
          active = FALSE;
          goto exit;
        } else if (!g_str_equal (str, "\n")) {
          dump_custom_tags (meta, str, *prop);
        }
        break;
      case GET_TAG:
        active = handle_tag_menu (appctx, *prop, GET_TAG, chosen_index);
        break;
      case SET_TAG:
        if (g_str_equal (*prop, "video-metadata"))
          active = handle_tag_menu (appctx, *prop, SET_TAG, chosen_index);
        break;
      default:
        break;
    }
  } else {
    switch (input) {
      case COLLECT_TAGS:
        active = collect_tags_menu_sessionmetadata (appctx, *prop,
            meta_collect);
        break;
      case APPLY_TAGS:
        active = apply_tags (appctx, meta_collect);
        break;
      default:
        break;
    }
  }

exit:
  if (meta != NULL) {
    delete meta;
    meta = NULL;
  }

  g_free (str);
  g_free (chosen_index);
  return active;
}

static gboolean
capture_metadata_menu (GstAppContext * appctx,
    gchar ** prop, ::camera::CameraMetadata *meta_collect)
{
  ::camera::CameraMetadata *meta = nullptr;
  GstElement *camsrc = NULL;
  gchar *str = NULL, *endptr = NULL;
  gboolean active = TRUE;
  gint input = 0;
  gchar *chosen_index = NULL;

  print_metadata_menu_for_capture (*prop);

  if (!wait_stdin_message (appctx->messages, &str))
    return FALSE;

  if (g_str_equal (str, MENU_BACK_OPTION)) {
    *prop = NULL;
    goto exit;
  }

  camsrc = select_element_from_pipeline (appctx, "qtiqmmfsrc", &chosen_index);
  if (NULL == camsrc) {
    g_printerr ("ERROR: camsrc is NULL\n");
    goto exit;
  }

  g_object_get (G_OBJECT (camsrc), *prop, &meta, NULL);
  gst_object_unref (camsrc);

  if (meta == NULL) {
    g_printerr ("ERROR: Meta not found\n");
    goto exit;
  }

  input = g_ascii_strtoll ((const gchar *) str, &endptr, 0);

  switch (input) {
    case LIST_ALL_TAGS:
      list_all_tags (meta);
      break;
    case DUMP_ALL_TAGS:
      dump_all_tags (meta, *prop);
      break;
    case DUMP_CUSTOM_TAGS:
      g_print ("Enter full path of config file (or press Enter to return): ");
      if (!wait_stdin_message (appctx->messages, &str)) {
        active = FALSE;
        goto exit;
      } else if (!g_str_equal (str, "\n")) {
        dump_custom_tags (meta, str, *prop);
      }
      break;
    case GET_TAG:
      active = handle_tag_menu (appctx, *prop, GET_TAG, chosen_index);
      break;
    case SET_TAG:
      active = handle_tag_menu (appctx, *prop, SET_TAG, chosen_index);
      break;
    case CAPTURE_TAG:
      active = capture_with_metadata (appctx, *prop, SET_TAG, chosen_index);
      break;
    default:
      break;
  }

exit:
  if (meta != NULL) {
    delete meta;
    meta = NULL;
  }

  g_free (str);
  g_free (chosen_index);
  return active;
}

static gboolean
handle_meta_menu (GstAppContext * appctx, gchar ** prop)
{
  const static gchar *prop_names[] = {"video-metadata", "image-metadata",
      "static-metadata", "session-metadata"};
  gchar *str = NULL;

  print_menu ();

  if (!wait_stdin_message (appctx->messages, &str))
    return FALSE;

  if (g_str_equal (str, QUIT_OPTION)) {
    g_free (str);
    return FALSE;
  }

  {
    gchar *endptr;
    gint input = g_ascii_strtoll ((const gchar *) str, &endptr, 0);

    if (input >= VIDEO_METADATA_OPTION && input <= SESSION_METADATA_OPTION)
      *prop = const_cast <gchar *> (prop_names[input-1]);
  }

  g_free (str);
  return TRUE;
}

static gboolean
handle_meta_menu_for_capture (GstAppContext * appctx, gchar ** capture)
{
  const static gchar *prop_names[] = {"video-metadata"};
  gchar *str = NULL;
  GstState current_state = GST_STATE_VOID_PENDING;

  // Validate pipeline is in PLAYING state
  gst_element_get_state (appctx->pipeline, &current_state, NULL, 0);
  if (current_state != GST_STATE_PLAYING) {
    g_printerr ("ERROR: Capture metadata can only be set in PLAYING state\n");
    return FALSE;
  }

  print_menu_for_capture ();

  if (!wait_stdin_message (appctx->messages, &str))
    return FALSE;

  if (g_str_equal (str, QUIT_OPTION)) {
    g_free (str);
    return FALSE;
  }

  {
    gchar *endptr;
    gint input = g_ascii_strtoll ((const gchar *) str, &endptr, 0);

    if (input == VIDEO_METADATA_OPTION)
      *capture = const_cast <gchar *> (prop_names[input-1]);
    else
      g_printerr ("Input is outside the GstMainMenuOption.\n");
  }

  g_free (str);
  return TRUE;
}

static gboolean
schedulable_signal_filter (const GSignalQuery * query)
{
  // The flush-buffers signal unlocks the encoder's stream lock, which this
  // sink pad probe does not hold. It stays available in the interactive
  // Plugin Mode.
  if (g_strcmp0 (query->signal_name, "flush-buffers") == 0)
    return FALSE;

  // A lone ltr-mark or ltr-use is not a valid case in the Frame Event
  // Scheduler, so both are offered only through the pair option below, which
  // also validates the GOP. They stay individually available in the
  // interactive Plugin Mode.
  if (g_strcmp0 (query->signal_name, "ltr-mark") == 0 ||
      g_strcmp0 (query->signal_name, "ltr-use") == 0)
    return FALSE;

  // A GstScheduledAction holds a single scalar GValue.
  if (query->n_params > 1)
    return FALSE;

  if (query->n_params == 1 && g_type_is_pointer (query->param_types[0]))
    return FALSE;

  return TRUE;
}

static void
print_c2venc_schedule_menu (GstElement * element, GstStructure * props,
    GstStructure * sigs, guint * pair_index)
{
  GString *options = g_string_new (NULL);
  guint index = 0;

  APPEND_MENU_HEADER (options);

  APPEND_SCHEDULABLE_PROPERTIES_SECTION (options);
  get_object_properties (G_OBJECT (element), GST_STATE_PLAYING, &index,
      props, options);

  APPEND_SCHEDULABLE_SIGNALS_SECTION (options);
  get_object_signals (G_OBJECT (element), &index, sigs, options,
      schedulable_signal_filter);

  APPEND_PAIR_SIGNALS_SECTION (options);
  *pair_index = index;
  g_string_append_printf (options, "   (%2u) %-25s: %s\n", index,
      "ltr-mark + ltr-use", "Schedule a ltr-mark + ltr-use pair, validated "
      "to fall in the same GOP");

  APPEND_OTHER_OPTS_SECTION (options);
  g_string_append_printf (options, "   (%2s) %-25s: %s\n", MENU_BACK_OPTION,
      "Back", "Return to the previous menu");

  g_print ("%s", options->str);
  g_string_free (options, TRUE);
  g_print ("\nChoose an option: ");
}

static gboolean
handle_schedule_property_menu (GstAppContext * appctx, GstElement * element,
    GstFrameScheduler * sched, const gchar * propname)
{
  GParamSpec *propspecs = g_object_class_find_property (
      G_OBJECT_GET_CLASS (element), propname);
  gboolean use_bin_file = FALSE;
  gchar **parts = NULL;
  gchar *input = NULL;
  guint64 target_frame = 0, suggested = 0;
  gboolean active = TRUE;

  // Property roi-mb-map-info carries thousands of scalar elements, so typing
  // it in as a "<>" literal is impractical; force bin-file input for this
  // specific property and skip the value-source question entirely. All
  // other array-type properties keep the generic direct-input/bin-file
  // choice below.
  gboolean force_bin_file = (propspecs->value_type == GST_TYPE_ARRAY &&
      g_str_equal (propname, "roi-mb-map-info"));

  if (force_bin_file) {
    use_bin_file = TRUE;
  } else if (propspecs->value_type == GST_TYPE_ARRAY &&
      !prompt_array_value_source (appctx->messages, &use_bin_file)) {
    active = FALSE;
    goto exit;
  }

  suggested = print_current_frame_hint (sched);
  if (propspecs->value_type == GST_TYPE_ARRAY) {
    g_print ("Enter '<target frame>,<%s>' (e.g. '%" G_GUINT64_FORMAT ",%s'): ",
        use_bin_file ? "bin file path" : "array value", suggested,
        use_bin_file ? "/data/misc/qmmf/roi.bin" : "<1,2,3>");
  } else {
    g_print ("Enter '<target frame>,<value>' (e.g. '%" G_GUINT64_FORMAT
        ",1'): ", suggested);
  }

  if (!wait_stdin_message (appctx->messages, &input)) {
    active = FALSE;
    goto exit;
  }

  parts = g_strsplit (input, ",", 2);
  if (g_strv_length (parts) != 2) {
    g_printerr ("Invalid input '%s', expected '<target frame>,<value>'\n",
        input);
    goto exit;
  }

  g_strstrip (parts[0]);
  if (!parse_strict_uint (parts[0], G_MAXUINT64, &target_frame)) {
    g_printerr ("Invalid frame number: '%s'\n", parts[0]);
    goto exit;
  }

  g_strstrip (parts[1]);

  if (propspecs->value_type == GST_TYPE_ARRAY && use_bin_file) {
    GValue value = G_VALUE_INIT;
    GError *error = NULL;

    if (build_array_gvalue_from_bin (propspecs, parts[1], &value,
        &error)) {
      frame_scheduler_add (sched, target_frame, FALSE, propname, &value);
      g_value_unset (&value);
    } else {
      g_printerr ("ERROR: Failed to build array from bin file: %s\n",
          error ? error->message : "unknown error");
      g_clear_error (&error);
    }
  } else {
    GValue value = G_VALUE_INIT;

    g_value_init (&value, G_PARAM_SPEC_VALUE_TYPE (propspecs));

    if (gst_value_deserialize (&value, parts[1]))
      frame_scheduler_add (sched, target_frame, FALSE, propname, &value);
    else
      g_printerr ("Failed to parse value '%s'\n", parts[1]);

    g_value_unset (&value);
  }

exit:
  g_strfreev (parts);
  g_free (input);
  return active;
}

static gboolean
handle_schedule_ltr_pair_menu (GstAppContext * appctx, GstElement * element,
    GstFrameScheduler * sched)
{
  gchar *input = NULL;
  gchar **parts = NULL;
  gboolean active = TRUE;
  guint64 mark_idx = 0, use_mask = 0;
  guint64 mark_frame = 0, use_frame = 0, suggested = 0;
  gint idr_interval = 0;
  GError *error = NULL;
  GValue mark_value = G_VALUE_INIT, use_value = G_VALUE_INIT;

  suggested = print_current_frame_hint (sched);
  g_print ("Enter '<mark idx>,<mark frame>,<use idx mask>,<use frame>' "
      "(e.g. '0,%" G_GUINT64_FORMAT ",1,%" G_GUINT64_FORMAT "'): ",
      suggested, suggested + SCHEDULE_LTR_PAIR_EXAMPLE_GAP);
  if (!wait_stdin_message (appctx->messages, &input)) {
    active = FALSE;
    goto exit;
  }

  parts = g_strsplit (input, ",", 4);

  if (g_strv_length (parts) != 4) {
    g_printerr ("Invalid input '%s', expected '<mark idx>,<mark frame>,"
        "<use idx mask>,<use frame>'\n", input);
    goto exit;
  }

  // Both ltr-mark and ltr-use take a guint argument, so bound both to
  // G_MAXUINT.
  g_strstrip (parts[0]);
  if (!parse_strict_uint (parts[0], G_MAXUINT, &mark_idx)) {
    g_printerr ("Invalid mark idx: '%s'\n", parts[0]);
    goto exit;
  }

  g_strstrip (parts[1]);
  if (!parse_strict_uint (parts[1], G_MAXUINT64, &mark_frame)) {
    g_printerr ("Invalid mark frame number: '%s'\n", parts[1]);
    goto exit;
  }

  g_strstrip (parts[2]);
  if (!parse_strict_uint (parts[2], G_MAXUINT, &use_mask)) {
    g_printerr ("Invalid use idx mask: '%s'\n", parts[2]);
    goto exit;
  }

  g_strstrip (parts[3]);
  if (!parse_strict_uint (parts[3], G_MAXUINT64, &use_frame)) {
    g_printerr ("Invalid use frame number: '%s'\n", parts[3]);
    goto exit;
  }

  g_object_get (G_OBJECT (element), "idr-interval", &idr_interval, NULL);

  if (!validate_same_gop (element, sched, idr_interval, mark_frame, use_frame,
      &error)) {
    g_printerr ("\nWARNING: GOP validation failed: %s, refusing to "
        "schedule.\n\n", error ? error->message : "unknown error");
    g_clear_error (&error);
    goto exit;
  }

  g_value_init (&mark_value, G_TYPE_UINT);
  g_value_set_uint (&mark_value, (guint) mark_idx);

  g_value_init (&use_value, G_TYPE_UINT);
  g_value_set_uint (&use_value, (guint) use_mask);

  // Each action is already reported by frame_scheduler_add().
  frame_scheduler_add_pair (sched, mark_frame, "ltr-mark", &mark_value,
      use_frame, "ltr-use", &use_value);

exit:
  g_strfreev (parts);
  g_value_unset (&mark_value);
  g_value_unset (&use_value);
  g_free (input);
  return active;
}

static gboolean
handle_schedule_signal_menu (GstAppContext * appctx,
    GstFrameScheduler * sched, guint signal_id)
{
  GSignalQuery query = {};
  gchar *input = NULL;
  guint64 target_frame = 0, suggested = 0;
  gboolean active = TRUE;

  g_signal_query (signal_id, &query);

  if (query.n_params == 0) {
    suggested = print_current_frame_hint (sched);
    g_print ("Enter target frame for '%s' (e.g. '%" G_GUINT64_FORMAT "'): ",
        query.signal_name, suggested);

    if (!wait_stdin_message (appctx->messages, &input)) {
      active = FALSE;
      goto exit;
    }

    if (!parse_strict_uint (input, G_MAXUINT64, &target_frame)) {
      g_printerr ("Invalid frame number: '%s'\n", input);
      goto exit;
    }

    frame_scheduler_add (sched, target_frame, TRUE, query.signal_name,
        NULL);
  } else {
    GType gtype = query.param_types[0];
    GValue value = G_VALUE_INIT;
    gchar **parts = NULL;
    GString *info = g_string_new (NULL);

    append_enum_value_hints (info, gtype);

    suggested = print_current_frame_hint (sched);
    g_string_append_printf (info,
        "Enter '<target frame>,<%s value>' (e.g. '%" G_GUINT64_FORMAT
        ",1'): ", g_type_name (gtype), suggested);
    g_print ("%s", info->str);
    g_string_free (info, TRUE);

    if (!wait_stdin_message (appctx->messages, &input)) {
      active = FALSE;
      goto exit;
    }

    parts = g_strsplit (input, ",", 2);
    if (g_strv_length (parts) != 2) {
      g_printerr ("Invalid input '%s', expected '<target frame>,<value>'"
          "\n", input);
      g_strfreev (parts);
      goto exit;
    }

    g_strstrip (parts[0]);
    if (!parse_strict_uint (parts[0], G_MAXUINT64, &target_frame)) {
      g_printerr ("Invalid frame number: '%s'\n", parts[0]);
      g_strfreev (parts);
      goto exit;
    }

    g_strstrip (parts[1]);
    g_value_init (&value, gtype);

    if (gst_value_deserialize (&value, parts[1]))
      frame_scheduler_add (sched, target_frame, TRUE, query.signal_name,
          &value);
    else
      g_printerr ("Failed to parse value '%s'\n", parts[1]);

    g_value_unset (&value);
    g_strfreev (parts);
  }

exit:
  g_free (input);
  return active;
}

static gboolean
handle_c2venc_schedule_menu (GstAppContext * appctx, gchar ** schedule)
{
  GstElement *element = NULL;
  GstFrameScheduler *sched = NULL;
  GstStructure *props = gst_structure_new_empty ("properties");
  GstStructure *sigs = gst_structure_new_empty ("signals");
  gchar *chosen_index = NULL;
  gchar *input = NULL;
  gchar *pair_str = NULL;
  guint pair_index = 0;
  gboolean active = TRUE;

  element = select_element_from_pipeline (appctx, "qtic2venc", &chosen_index);
  g_free (chosen_index);

  if (element == NULL) {
    g_printerr ("ERROR: No qtic2venc element found/selected in the "
        "pipeline!\n");
    *schedule = NULL;
    gst_structure_free (props);
    gst_structure_free (sigs);
    return TRUE;
  }

  sched = ensure_frame_scheduler (element);
  if (sched == NULL) {
    gst_object_unref (element);
    *schedule = NULL;
    gst_structure_free (props);
    gst_structure_free (sigs);
    return TRUE;
  }

  print_c2venc_schedule_menu (element, props, sigs, &pair_index);

  if (!wait_stdin_message (appctx->messages, &input)) {
    active = FALSE;
    goto exit;
  }

  if (g_str_equal (input, MENU_BACK_OPTION)) {
    *schedule = NULL;
    goto exit;
  }

  if (gst_structure_has_field (props, input)) {
    const gchar *propname = gst_structure_get_string (props, input);

    active = handle_schedule_property_menu (appctx, element, sched, propname);
  } else if (gst_structure_has_field (sigs, input)) {
    guint signal_id = 0;

    gst_structure_get_uint (sigs, input, &signal_id);
    active = handle_schedule_signal_menu (appctx, sched, signal_id);
  } else {
    pair_str = g_strdup_printf ("%u", pair_index);

    if (g_str_equal (input, pair_str))
      active = handle_schedule_ltr_pair_menu (appctx, element, sched);
    else
      g_printerr ("Invalid option: '%s'\n", input);
  }

exit:
  // Note that *schedule stays non-NULL on success so the Scheduler menu stays
  // open; only MENU_BACK_OPTION clears it.
  g_free (pair_str);
  g_free (input);
  gst_structure_free (props);
  gst_structure_free (sigs);
  gst_object_unref (element);
  return active;
}

static void
print_pipeline_options (GstElement * pipeline)
{
  GString *options = g_string_new (NULL);

  APPEND_MENU_HEADER (options);

  APPEND_PIPELINE_CONTROLS_SECTION (options);
  g_string_append_printf (options, "   (%s) %-25s: %s\n", NULL_STATE_OPTION,
      "NULL", "Set the pipeline into NULL state");
  g_string_append_printf (options, "   (%s) %-25s: %s\n", READY_STATE_OPTION,
      "READY", "Set the pipeline into READY state");
  g_string_append_printf (options, "   (%s) %-25s: %s\n", PAUSED_STATE_OPTION,
      "PAUSED", "Set the pipeline into PAUSED state");
  g_string_append_printf (options, "   (%s) %-25s: %s\n", PLAYING_STATE_OPTION,
      "PLAYING", "Set the pipeline into PLAYING state");

  APPEND_OTHER_OPTS_SECTION (options);
  g_string_append_printf (options, "   (%s) %-25s: %s\n", CHECK_METADATA_OPTION,
      "META", "Check or set metadata in READY/PAUSED/PLAYING state");
  g_string_append_printf (options, "   (%s) %-25s: %s\n", CAPTURE_META_OPTION,
      "Capture with META", "Input metadata for image capture");
  g_string_append_printf (options, "   (%s) %-25s: %s\n", PLUGIN_MODE_OPTION,
      "Plugin Mode", "Choose a plugin which to control");
  g_string_append_printf (options, "   (%s) %-25s: %s\n", SCHEDULE_OPTION,
      "Frame Event Scheduler", "Schedule qtic2venc runtime property/signal "
      "updates for a future target frame");
  g_string_append_printf (options, "   (%s) %-25s: %s\n", QUIT_OPTION,
      "Quit", "Exit the application");

  g_print ("%s", options->str);
  g_string_free (options, TRUE);
}

static gboolean
gst_pipeline_menu (GstAppContext *appctx, GstElement ** element, gchar ** prop,
    gchar ** capture, gchar ** schedule)
{
  gchar *input = NULL;
  gboolean active = TRUE;
  static GstState target_state = GST_STATE_VOID_PENDING;

  GstElement * pipeline  = appctx->pipeline;
  GAsyncQueue * messages = appctx->messages;

  print_pipeline_options (pipeline);

  g_print ("\n\nChoose an option: ");

  // If FALSE is returned termination signal has been issued.
  if (!wait_stdin_message (messages, &input))
    return FALSE;

  if (g_str_equal (input, NULL_STATE_OPTION)) {
    if (!update_pipeline_state (pipeline, messages, GST_STATE_NULL)) {
      active = FALSE;
      goto exit;
    }

  } else if (g_str_equal (input, READY_STATE_OPTION)) {
    if (!update_pipeline_state (pipeline, messages, GST_STATE_READY)) {
      active = FALSE;
      goto exit;
    }

  } else if (g_str_equal (input, PAUSED_STATE_OPTION)) {
    if (!update_pipeline_state (pipeline, messages, GST_STATE_PAUSED)) {
      active = FALSE;
      goto exit;
    }

  } else if (g_str_equal (input, PLAYING_STATE_OPTION)) {
    if (!update_pipeline_state (pipeline, messages, GST_STATE_PLAYING)) {
      active = FALSE;
      goto exit;
    }

  } else if (g_str_equal (input, CHECK_METADATA_OPTION)) {
    gst_element_get_state (pipeline, &target_state, NULL, 0);

    if (target_state != GST_STATE_NULL) {
      g_print ("\nCheck metadata now: \n");
      if ((*prop) == NULL)
        active = handle_meta_menu (appctx, prop);
      else {
        g_printerr ("(*prop) == NULL in gst_pipeline_menu()\n");
        active = FALSE;
      }
      goto exit;
    } else {
      g_print ("\nGST State cannot be set or check in NULL state.\n");
      active = FALSE;
      goto exit;
    }

  } else if (g_str_equal (input, CAPTURE_META_OPTION)) {
    gst_element_get_state (pipeline, &target_state, NULL, 0);

    if (target_state == GST_STATE_PLAYING) {
      g_print ("\nCheck metadata now: \n");
      if ((*prop) == NULL)
        active = handle_meta_menu_for_capture (appctx, capture);
      else {
        g_printerr ("(*prop) == NULL in handle_meta_menu_for_capture()\n");
        active = FALSE;
      }
      goto exit;
    } else {
      g_print ("\nMetadata for capture should be set or check in PLAYING state.\n");
      active = FALSE;
      goto exit;
    }

  } else if (g_str_equal (input, SCHEDULE_OPTION)) {
    gst_element_get_state (pipeline, &target_state, NULL, 0);

    if (target_state == GST_STATE_PLAYING) {
      if ((*schedule) == NULL) {
        *schedule = const_cast <gchar *> ("qtic2venc-schedule");
      } else {
        g_printerr ("Unexpected non-NULL schedule state in "
            "gst_pipeline_menu()\n");
        active = FALSE;
      }
      goto exit;
    } else {
      g_printerr ("\nWARNING: Frame-scheduled actions can only be set in "
          "PLAYING state. Currently in %s state.\n",
          gst_element_state_get_name (target_state));
      goto exit;
    }

  } else if (g_str_equal (input, PLUGIN_MODE_OPTION)) {
    GstStructure *plugins = gst_structure_new_empty ("plugins");

    // Print a graph with all plugins in the pipeline.
    print_pipeline_elements (pipeline, plugins, NULL);

    // Choose a plugin to control.
    g_print ("\nEnter plugin name or its index (or press Enter to return): ");

    // If FALSE is returned termination signal has been issued.
    if (!wait_stdin_message (messages, &input)) {
      gst_structure_free (plugins);
      active = FALSE;
      goto exit;
    }

    if (gst_structure_has_field (plugins, input)) {
      const gchar *name = gst_structure_get_string (plugins, input);

      if ((*element = gst_bin_get_by_name (GST_BIN (pipeline), name)) == NULL)
        g_printerr ("Invalid plugin index!\n");

    } else if (!g_str_equal (input, "")) {
      if ((*element = gst_bin_get_by_name (GST_BIN (pipeline), input)) == NULL)
        g_printerr ("Invalid plugin name!\n");
    }

    gst_structure_free (plugins);
  } else if (g_str_equal (input, QUIT_OPTION)) {
    g_print ("\nQuit pressed!!\n");

    update_pipeline_state (pipeline, messages, GST_STATE_NULL);
    active = FALSE;
    goto exit;
  }

exit:
  g_free (input);
  return active;
}

static void
print_property_info (GObject * object, GParamSpec *propspecs)
{
  GString *info = g_string_new (NULL);

  APPEND_SECTION_SEPARATOR (info);

  switch (G_PARAM_SPEC_VALUE_TYPE (propspecs)) {
    case G_TYPE_UINT: {
      guint value;
      GParamSpecUInt *range = G_PARAM_SPEC_UINT (propspecs);
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %u, Range: %u - %u\n",
          value, range->minimum, range->maximum);
      break;
    }
    case G_TYPE_INT: {
      gint value;
      GParamSpecInt *range = G_PARAM_SPEC_INT (propspecs);
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %d, Range: %d - %d\n",
          value, range->minimum, range->maximum);
      break;
    }
    case G_TYPE_ULONG: {
      gulong value;
      GParamSpecULong *range = G_PARAM_SPEC_ULONG (propspecs);
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %lu, Range: %lu - %lu\n",
          value, range->minimum, range->maximum);
      break;
    }
    case G_TYPE_LONG: {
      glong value;
      GParamSpecLong *range = G_PARAM_SPEC_LONG (propspecs);
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %ld, Range: %ld - %ld\n",
          value, range->minimum, range->maximum);
      break;
    }
    case G_TYPE_UINT64: {
      guint64 value;
      GParamSpecUInt64 *range = G_PARAM_SPEC_UINT64 (propspecs);
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %" G_GUINT64_FORMAT ", "
          "Range: %" G_GUINT64_FORMAT " - %" G_GUINT64_FORMAT "\n", value,
          range->minimum, range->maximum);
      break;
    }
    case G_TYPE_INT64: {
      gint64 value;
      GParamSpecInt64 *range = G_PARAM_SPEC_INT64 (propspecs);
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %" G_GINT64_FORMAT ", "
          "Range: %" G_GINT64_FORMAT " - %" G_GINT64_FORMAT "\n", value,
          range->minimum, range->maximum);
      break;
    }
    case G_TYPE_FLOAT: {
      gfloat value;
      GParamSpecFloat *range = G_PARAM_SPEC_FLOAT (propspecs);
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %15.7g, "
          "Range: %15.7g - %15.7g\n", value, range->minimum, range->maximum);
      break;
    }
    case G_TYPE_DOUBLE: {
      gdouble value;
      GParamSpecDouble *range = G_PARAM_SPEC_DOUBLE (propspecs);
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %15.7g, "
          "Range: %15.7g - %15.7g\n", value, range->minimum, range->maximum);
      break;
    }
    case G_TYPE_BOOLEAN: {
      gboolean value;
      g_object_get (object, propspecs->name, &value, NULL);

      g_string_append_printf (info, " Current value: %s, Possible values: "
          "0(false), 1(true)\n", value ? "true" : "false");
      break;
    }
    case G_TYPE_STRING: {
      gchar *value;
      g_object_get (object, propspecs->name, &value, NULL);
      g_string_append_printf (info, " Current value: %s\n", value);
      break;
    }
    default:
      if (G_IS_PARAM_SPEC_ENUM (propspecs)) {
        GEnumClass *enumklass = NULL;
        const gchar *nick = "";
        gint value = 0;
        guint idx = 0;

        g_object_get (object, propspecs->name, &value, NULL);
        enumklass = G_ENUM_CLASS (g_type_class_ref (propspecs->value_type));

        for (idx = 0; idx < enumklass->n_values; idx++) {
          GEnumValue *genum = &(enumklass->values[idx]);

          if (genum->value == value)
            nick = genum->value_nick;

          g_string_append_printf (info, "   (%d): %-16s - %s\n",
              genum->value, genum->value_nick, genum->value_name);
        }

        g_type_class_unref (enumklass);

        g_string_append_printf (info, "\n Current value: %d, \"%s\"\n",
            value, nick);
      } else if (propspecs->value_type == GST_TYPE_ARRAY) {
        GValue value = G_VALUE_INIT;
        gchar *string = NULL;

        g_value_init (&value, GST_TYPE_ARRAY);
        g_object_get_property (object, propspecs->name, &value);

        string = gst_value_serialize (&value);
        g_string_append_printf (info, "\n Current value: %s\n", string);

        g_value_unset (&value);
        g_free (string);
      } else if (propspecs->value_type == GST_TYPE_STRUCTURE) {
        GValue value = G_VALUE_INIT;
        GstStructure *structure = NULL;
        gchar *string = NULL;

        g_value_init (&value, GST_TYPE_STRUCTURE);
        g_object_get_property (object, propspecs->name, &value);

        structure = GST_STRUCTURE (g_value_dup_boxed (&value));
        g_value_unset (&value);

        string = gst_structure_to_string (structure);
        gst_structure_free (structure);

        g_string_append_printf (info, "\n Current value: %s\n", string);
        g_free (string);
      } else {
        g_string_append_printf (info, "Unknown type %ld \"%s\"\n",
            (glong) propspecs->value_type, g_type_name (propspecs->value_type));
      }
      break;
  }

  APPEND_SECTION_SEPARATOR (info);

  g_print ("%s", info->str);
  g_string_free (info, TRUE);
}

static gboolean
gst_property_menu (GstElement * element, GAsyncQueue * messages,
    const gchar * propname)
{
  GObject *object = NULL;
  GParamSpec *propspecs = NULL;
  gchar *input = NULL, **strings = NULL;

  // Split the string in order to check whether it is pad property.
  strings = g_strsplit (propname, "::", 2);

  // In case property belongs to a pad get reference to that pad by name.
  object = (g_strv_length (strings) != 2) ? G_OBJECT (element) :
      G_OBJECT (gst_element_get_static_pad (element, strings[0]));

  // In case property belongs to a pad get pad property name.
  propname = (g_strv_length (strings) != 2) ? propname : strings[1];

  // Get the property specs structure.
  propspecs =
      g_object_class_find_property (G_OBJECT_GET_CLASS (object), propname);

  print_property_info (object, propspecs);

  if (propspecs->flags & G_PARAM_WRITABLE) {
    // Array properties here keep the gst-launch "<>" literal syntax; bin-file
    // input is only offered in Frame Scheduler Mode.
    g_print ("\nEnter value (or press Enter to keep current one): ");

    // If FALSE is returned termination signal has been issued.
    if (!wait_stdin_message (messages, &input)) {
      if (GST_IS_PAD (object))
        gst_object_unref (object);

      g_strfreev (strings);
      return FALSE;
    }

    // If it's not an empty string deserialize the string to a GValue.
    if (!g_str_equal (input, "")) {
      GValue value = G_VALUE_INIT;
      g_value_init (&value, G_PARAM_SPEC_VALUE_TYPE (propspecs));

      if (gst_value_deserialize (&value, input))
        g_object_set_property (object, propname, &value);

      g_value_unset (&value);
    }
  } else if (propspecs->flags & G_PARAM_READABLE) {
    g_print ("\nRead-Only property. Press Enter to continue...");
  }

  g_free (input);

  // Unreference in case the object was a pad.
  if (GST_IS_PAD (object))
    gst_object_unref (object);

  g_strfreev (strings);
  return TRUE;
}

static gboolean
gst_element_menu (GstElement ** element, GAsyncQueue * messages)
{
  GstStructure *props = NULL, *signals = NULL;
  gchar *input = NULL;
  gboolean active = TRUE;

  props = gst_structure_new_empty ("properties");
  signals = gst_structure_new_empty ("signals");

  print_element_options (*element, props, signals, FALSE);

  g_print ("\n\nChoose an option: ");

  // If FALSE is returned termination signal has been issued.
  active = wait_stdin_message (messages, &input);

  // Handle the chosen option if not signalled to quit.
  if (active && gst_structure_has_field (props, input)) {
    const gchar *name = gst_structure_get_string (props, input);

    active = gst_property_menu (*element, messages, name);
  } else if (active && gst_structure_has_field (signals, input)) {
    guint signal_id = 0;

    gst_structure_get_uint (signals, input, &signal_id);
    active = gst_signal_menu (*element, messages, signal_id, NO_META_OPTION);
  } else if (active && g_str_equal (input, MENU_BACK_OPTION)) {
    gst_object_unref (*element);
    *element = NULL;
  } else if (active) {
    g_print ("Invalid option: '%s'\n", input);
  }

  g_free (input);

  gst_structure_free (props);
  gst_structure_free (signals);

  return active;
}

static gpointer
main_menu (gpointer userdata)
{
  GstAppContext *appctx = GST_APP_CONTEXT_CAST (userdata);
  GstElement *element = NULL;
  gchar *prop = NULL;
  gchar *capture = NULL;
  gchar *schedule = NULL;
  gboolean active = TRUE;

  ::camera::CameraMetadata *meta_collect = nullptr;
  meta_collect = new ::camera::CameraMetadata(128, 128);

  while (active) {
    // In case no element has been chosen enter in the pipeline menu.
    if (NULL == element && prop == NULL && capture == NULL && schedule == NULL)
      active = gst_pipeline_menu (appctx, &element, &prop, &capture, &schedule);
    else if (NULL != element && prop == NULL)
      active = gst_element_menu (&element, appctx->messages);
    else if (NULL == element && prop != NULL && capture == NULL)
      active = handle_metadata_menu (appctx, &prop, meta_collect);
    else if (NULL == element && prop == NULL && capture != NULL)
      active = capture_metadata_menu (appctx, &capture, meta_collect);
    else if (NULL == element && prop == NULL && capture == NULL &&
        schedule != NULL)
      active = handle_c2venc_schedule_menu (appctx, &schedule);
    else
      g_printerr ("Invalid menu state, element != NULL && prop != NULL\n");
  }

  if (meta_collect != NULL) {
    delete meta_collect;
    meta_collect = NULL;
  }

  if (element != NULL)
    gst_object_unref (element);

  update_pipeline_state (appctx->pipeline, appctx->messages, GST_STATE_NULL);

  g_main_loop_quit (appctx->mloop);
  return NULL;
}

gint
main (gint argc, gchar *argv[])
{
  GstAppContext *appctx;
  GOptionContext *optctx;
  GstElement *element = NULL;
  GstBus *bus = NULL;
  GIOChannel *gio = NULL;
  GThread *mthread = NULL;
  GError *error = NULL;
  FILE *ts_file = NULL, *umeta_file = NULL, *rmeta_file = NULL;
  gchar *pipeline = NULL, *ts_path = NULL, *umeta_path = NULL,
      *rmeta_path = NULL;
  guint bus_watch_id = 0, intrpt_watch_id = 0, stdin_watch_id = 0;
  gint status = -1;

  g_set_prgname ("gst-camera-metadata-example");

  // Ignore SIGHUP so the process is not killed when the controlling terminal
  // (e.g. adb shell over USB) is disconnected. The pipeline keeps running
  // and can still be stopped via SIGINT (handle_interrupt_signal) or SIGTERM.
  signal (SIGHUP,  SIG_IGN);

  // Ignore SIGPIPE so that writes to a closed stdout/stderr (after the pty
  // goes away) do not terminate the process.
  signal (SIGPIPE, SIG_IGN);

  // Initialize GST library.
  gst_init (&argc, &argv);

  GOptionEntry options[] = {
    {"custom-pipeline", 'p', 0, G_OPTION_ARG_STRING, &pipeline,
        "Provide pipeline manually", NULL},
    {"display", 'd', 0, G_OPTION_ARG_NONE, &display,
        "Show preview on display", NULL},
    {"timestamps-location", 't', 0, G_OPTION_ARG_FILENAME, &ts_path,
        "File in which original timestamps will be recorded", NULL},
    {"urgent-meta-location", 'u', 0, G_OPTION_ARG_FILENAME, &umeta_path,
        "File in which urgent-metadata tags' values will be recorded", NULL},
    {"result-meta-location", 'r', 0, G_OPTION_ARG_FILENAME, &rmeta_path,
        "File in which result-metadata tags' values will be recorded", NULL},
    {NULL}
  };

  optctx = g_option_context_new ("");
  g_option_context_add_main_entries (optctx, options, NULL);
  g_option_context_add_group (optctx, gst_init_get_option_group ());

  if (!g_option_context_parse (optctx, &argc, &argv, &error)) {
    g_printerr ("ERROR: Couldn't initialize: %s\n",
        GST_STR_NULL (error->message));

    g_option_context_free (optctx);
    g_clear_error (&error);

    gst_app_context_free (appctx);
    return -1;
  }
  g_option_context_free (optctx);

  if ((appctx = gst_app_context_new ()) == NULL) {
    g_printerr ("ERROR: Couldn't create app context!\n");
    return -1;
  }

  if (pipeline == NULL && display)
    pipeline = g_strdup (GST_CAMERA_PIPELINE_DISPLAY);
  else if (pipeline == NULL)
    pipeline = g_strdup (GST_CAMERA_PIPELINE);

  g_print ("Creating pipeline %s\n", pipeline);

  appctx->pipeline = gst_parse_launch (pipeline, &error);

  // Check for errors on pipe creation.
  if ((NULL == appctx->pipeline) && (error != NULL)) {
    g_printerr ("ERROR: Failed to create pipeline, error: %s!\n",
        GST_STR_NULL (error->message));
    g_clear_error (&error);

    goto exit;
  } else if ((NULL == appctx->pipeline) && (NULL == error)) {
    g_printerr ("ERROR: Failed to create pipeline, unknown error!\n");

    goto exit;
  } else if ((appctx->pipeline != NULL) && (error != NULL)) {
    g_printerr ("ERROR: Erroneous pipeline, error: %s!\n",
        GST_STR_NULL (error->message));

    g_clear_error (&error);
    goto exit;
  }

  // Open file for dumping camera timestamp from new-sample callback of appsink.
  if ((element =
      get_element_from_pipeline (appctx->pipeline, "appsink")) != NULL &&
          ts_path != NULL && (ts_file = fopen (ts_path, "w")) == NULL) {
    g_printerr ("ERROR: Failed to open file for recording camera timestamp\n");
    gst_object_unref (element);
    goto exit;
  } else if (element != NULL) {
    g_signal_connect (element, "new-sample", G_CALLBACK (new_sample), ts_file);
    gst_object_unref (element);
  }

  if ((element =
      get_element_from_pipeline (appctx->pipeline, "qtiqmmfsrc")) == NULL) {
    g_printerr ("ERROR: No camera plugin found in pipeline, can't proceed.\n");
    goto exit;
  }

  // Open file for dumping urgent-metadata tags' values.
  if (umeta_path != NULL && (umeta_file = fopen (umeta_path, "w")) == NULL) {
    g_printerr ("ERROR: Failed to open file for recording urgent-metadata tags\n");
    goto exit;
  } else if (umeta_path != NULL) {
    g_signal_connect (element, "urgent-metadata",
        G_CALLBACK (urgent_metadata), umeta_file);
  }

  // Open file for dumping result-metadata tags' values.
  if (rmeta_path != NULL && (rmeta_file = fopen (rmeta_path, "w")) == NULL) {
    g_printerr ("ERROR: Failed to open file for recording result-metadata tags\n");
    goto exit;
  } else if (rmeta_path != NULL) {
    g_signal_connect (element, "result-metadata",
        G_CALLBACK (result_metadata), rmeta_file);
  }

  gst_object_unref (element);

  // Pre-install the frame scheduler probe on qtic2venc (if present) so it
  // starts matching pending scheduled actions against incoming frames as
  // early as possible.
  if ((element =
      get_element_from_pipeline (appctx->pipeline, "qtic2venc")) != NULL) {
    ensure_frame_scheduler (element);
    gst_object_unref (element);
  }

  // Initialize main loop.
  if ((appctx->mloop = g_main_loop_new (NULL, FALSE)) == NULL) {
    g_printerr ("ERROR: Failed to create Main loop!\n");
    goto exit;
  }

  // Initiate the menu thread.
  if ((mthread = g_thread_new ("MainMenu", main_menu, appctx)) == NULL) {
    g_printerr ("ERROR: Failed to create menu thread!\n");
    goto exit;
  }

  // Retrieve reference to the pipeline's bus.
  if ((bus = gst_pipeline_get_bus (GST_PIPELINE (appctx->pipeline))) == NULL) {
    g_printerr ("ERROR: Failed to retrieve pipeline bus!\n");
    goto exit;
  }

  // Create a GIOChannel to listen to the standard input stream.
  if ((gio = g_io_channel_unix_new (fileno (stdin))) == NULL) {
    g_printerr ("ERROR: Failed to initialize I/O support! %.30s\n", SPACE);
    gst_object_unref (bus);
    goto exit;
  }

  // Watch for messages on the pipeline's bus.
  bus_watch_id = gst_bus_add_watch (bus, handle_bus_message, appctx);
  gst_object_unref (bus);

  // Watch for user's input on stdin.
  stdin_watch_id = g_io_add_watch (gio,
      GIOCondition (G_IO_PRI | G_IO_IN), handle_stdin_source, appctx);
  g_io_channel_unref (gio);

  // Register function for handling interrupt signals with the main loop.
  intrpt_watch_id = g_unix_signal_add (SIGINT, handle_interrupt_signal, appctx);

  // Run main loop.
  g_main_loop_run (appctx->mloop);

  // Wait until main menu thread finishes.
  g_thread_join (mthread);

  g_source_remove (bus_watch_id);
  g_source_remove (intrpt_watch_id);
  g_source_remove (stdin_watch_id);

  status = 0;

exit:
  g_free (pipeline);
  g_free (ts_path);
  g_free (umeta_path);
  g_free (rmeta_path);

  if (ts_file != NULL)
    fclose (ts_file);

  if (umeta_file != NULL)
    fclose (umeta_file);

  if (rmeta_file != NULL)
    fclose (rmeta_file);

  gst_app_context_free (appctx);

  gst_deinit ();
  return status;
}
