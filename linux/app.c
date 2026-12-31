#include "provider.h"

#include <curl/curl.h>
#include <gtk/gtk.h>
#include <libsecret/secret.h>
#include <string.h>

static const SecretSchema key_schema = {
    .name = "com.thewritingapp.Rephrase",
    .flags = SECRET_SCHEMA_NONE,
    .attributes = {{"provider", SECRET_SCHEMA_ATTRIBUTE_STRING}, {NULL, 0}},
};
static const char *const tones[] = {"Natural", "Formal", "Casual", "Academic", "Concise", "Friendly"};

typedef struct {
    int provider;
    int count;
    int tone;
} Preferences;

typedef struct {
    GtkWidget *window;
    GtkWidget *editor;
    GtkWidget *editor_scroll;
    GtkWidget *rewrite;
    GtkWidget *status;
    GtkWidget *results;
    GtkWidget *results_scroll;
    Preferences preferences;
    gboolean busy;
    gboolean closing;
} App;

typedef struct {
    App *app;
    GtkWindow *window;
    GtkDropDown *provider;
    GtkDropDown *count;
    GtkWidget *keys[2];
    GtkWidget *saved[2];
    GtkWidget *status;
} Settings;

typedef struct {
    int provider;
    int count;
    char *body;
    char *key;
} Request;

static char *preferences_path(void) {
    return g_build_filename(g_get_user_config_dir(), "rephrase", "preferences.ini", NULL);
}

static int preference(GKeyFile *file, const char *name, int fallback, int minimum, int maximum) {
    GError *error = NULL;
    int value = g_key_file_get_integer(file, "Rephrase", name, &error);
    gboolean valid = !error && value >= minimum && value <= maximum;
    g_clear_error(&error);
    return valid ? value : fallback;
}

static Preferences load_preferences(void) {
    char *path = preferences_path();
    GKeyFile *file = g_key_file_new();
    g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL);
    Preferences values = {
        .provider = preference(file, "Provider", 0, 0, 1),
        .count = preference(file, "VariationCount", 4, 1, 10),
        .tone = preference(file, "Tone", 0, 0, (int)G_N_ELEMENTS(tones) - 1),
    };
    g_key_file_unref(file);
    g_free(path);
    return values;
}

static gboolean save_preferences(Preferences values) {
    char *path = preferences_path();
    char *directory = g_path_get_dirname(path);
    gboolean saved = FALSE;
    if (g_mkdir_with_parents(directory, 0700) == 0) {
        GKeyFile *file = g_key_file_new();
        g_key_file_set_integer(file, "Rephrase", "Provider", values.provider);
        g_key_file_set_integer(file, "Rephrase", "VariationCount", values.count);
        g_key_file_set_integer(file, "Rephrase", "Tone", values.tone);
        gsize length;
        char *data = g_key_file_to_data(file, &length, NULL);
        saved = g_file_set_contents_full(path, data, (gssize)length, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
        g_free(data);
        g_key_file_unref(file);
    }
    g_free(directory);
    g_free(path);
    return saved;
}

static GtkWidget *label(const char *text) {
    GtkWidget *widget = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(widget), 0);
    return widget;
}

static void accessible_label(GtkWidget *widget, const char *text) {
    gtk_accessible_update_property(GTK_ACCESSIBLE(widget), GTK_ACCESSIBLE_PROPERTY_LABEL, text, -1);
}

static void set_status(App *app, const char *text) {
    gtk_label_set_text(GTK_LABEL(app->status), text);
}

static void ready_status(App *app) {
    int count = app->preferences.count;
    char *status = g_strdup_printf("%s · %d %s", provider_name(app->preferences.provider), count,
        count == 1 ? "rewrite" : "rewrites");
    set_status(app, status);
    g_free(status);
}

static char *editor_text(App *app) {
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->editor));
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buffer, &start, &end);
    return gtk_text_buffer_get_text(buffer, &start, &end, TRUE);
}

static void resize_editor(App *app, const char *text, int width) {
    if (width <= 22) return;
    PangoLayout *layout = gtk_widget_create_pango_layout(app->editor, text);
    pango_layout_set_width(layout, (width - 22) * PANGO_SCALE);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    int height = 0;
    pango_layout_get_pixel_size(layout, NULL, &height);
    g_object_unref(layout);
    int target = CLAMP(height + 16, 36, 150);
    if (target != gtk_scrolled_window_get_min_content_height(GTK_SCROLLED_WINDOW(app->editor_scroll))) {
        gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(app->editor_scroll), target);
    }
}

static void editor_changed(GtkTextBuffer *buffer, App *app) {
    (void)buffer;
    char *text = editor_text(app);
    resize_editor(app, text, gtk_widget_get_width(app->editor_scroll));
    gtk_widget_set_sensitive(app->rewrite, !app->busy && *g_strstrip(text));
    g_free(text);
}

static void editor_width_changed(GtkDrawingArea *area, int width, int height, App *app) {
    (void)area;
    (void)height;
    char *text = editor_text(app);
    resize_editor(app, text, width);
    g_free(text);
}

static void choose_tone(GtkToggleButton *button, App *app) {
    if (!gtk_toggle_button_get_active(button)) return;
    app->preferences.tone = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "tone"));
    save_preferences(app->preferences);
}

static void copy_rewrite(GtkButton *button, App *app) {
    GtkWidget *text = gtk_button_get_child(button);
    gdk_clipboard_set_text(gtk_widget_get_clipboard(app->window), gtk_label_get_text(GTK_LABEL(text)));
    set_status(app, "Copied to clipboard.");
}

static void present_results(App *app, GPtrArray *values) {
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(app->results))) {
        gtk_box_remove(GTK_BOX(app->results), child);
    }
    for (guint index = 0; values && index < values->len; ++index) {
        const char *value = g_ptr_array_index(values, index);
        GtkWidget *button = gtk_button_new();
        GtkWidget *text = label(value);
        gtk_label_set_wrap(GTK_LABEL(text), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(text), PANGO_WRAP_WORD_CHAR);
        gtk_widget_set_margin_top(text, 6);
        gtk_widget_set_margin_bottom(text, 6);
        gtk_button_set_child(GTK_BUTTON(button), text);
        accessible_label(button, value);
        gtk_widget_set_tooltip_text(button, "Copy rewrite");
        g_signal_connect(button, "clicked", G_CALLBACK(copy_rewrite), app);
        gtk_box_append(GTK_BOX(app->results), button);
    }
    gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(app->results_scroll)), 0);
}

static gboolean valid_key(const char *key) {
    if (strlen(key) > 2048) return FALSE;
    for (; *key; ++key) {
        if ((unsigned char)*key < 33 || (unsigned char)*key > 126) return FALSE;
    }
    return TRUE;
}

static char *read_key(int provider, GError **error) {
    return secret_password_lookup_sync(&key_schema, NULL, error, "provider", provider_name(provider), NULL);
}

static void request_free(gpointer data) {
    Request *request = data;
    rephrase_free_request(request->body);
    secret_password_free(request->key);
    g_free(request);
}

static void response_free(gpointer data) {
    rewrite_response_free(data);
}

static void run_request(GTask *task, gpointer source, gpointer data, GCancellable *cancellable) {
    (void)source;
    (void)cancellable;
    Request *request = data;
    g_task_return_pointer(task, fetch_rewrites(request->provider, request->count, request->body, request->key),
        response_free);
}

static void finish_request(GObject *window, GAsyncResult *async, gpointer data) {
    (void)window;
    App *app = data;
    RewriteResponse *response = g_task_propagate_pointer(G_TASK(async), NULL);
    if (!app->closing) {
        app->busy = FALSE;
        editor_changed(NULL, app);
        if (response) {
            present_results(app, response->rewrites);
            set_status(app, response->error ? response->error : "Click a rewrite to copy it.");
        }
    }
    rewrite_response_free(response);
}

static void start_rewrite(GSimpleAction *action, GVariant *parameter, gpointer data) {
    (void)action;
    (void)parameter;
    App *app = data;
    if (app->busy) return;

    char *sentence = editor_text(app);
    if (!*g_strstrip(sentence)) {
        g_free(sentence);
        return;
    }
    int provider = app->preferences.provider;
    int count = app->preferences.count;
    char *body = rephrase_request(provider, app->preferences.tone, count, sentence);
    g_free(sentence);
    if (!body) {
        set_status(app, "Use plain text up to 16,000 UTF-8 bytes.");
        return;
    }
    GError *error = NULL;
    char *key = read_key(provider, &error);
    if (!key || !*key || !valid_key(key)) {
        char *status = error
            ? g_strdup("Couldn’t access the system keyring. Check that Secret Service is running and unlocked.")
            : g_strdup_printf("Add your %s API key in Settings.", provider_name(provider));
        set_status(app, status);
        g_free(status);
        g_clear_error(&error);
        if (key) secret_password_free(key);
        rephrase_free_request(body);
        return;
    }

    Request *request = g_new0(Request, 1);
    *request = (Request){provider, count, body, key};
    app->busy = TRUE;
    gtk_widget_set_sensitive(app->rewrite, FALSE);
    present_results(app, NULL);
    char *status = g_strdup_printf("Rephrasing with %s…", provider_name(provider));
    set_status(app, status);
    g_free(status);
    GTask *task = g_task_new(app->window, NULL, finish_request, app);
    g_task_set_task_data(task, request, request_free);
    g_task_run_in_thread(task, run_request);
    g_object_unref(task);
}

static void refresh_key(Settings *settings, int provider) {
    GError *error = NULL;
    char *value = read_key(provider, &error);
    gtk_editable_set_text(GTK_EDITABLE(settings->keys[provider]), "");
    gtk_label_set_text(GTK_LABEL(settings->saved[provider]),
        error ? "Keyring unavailable" : value && *value ? "Key saved" : "No key saved");
    if (value) secret_password_free(value);
    g_clear_error(&error);
}

static void save_settings(GtkButton *button, Settings *settings) {
    (void)button;
    g_autofree char *openai_key = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(settings->keys[0]))));
    g_autofree char *claude_key = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(settings->keys[1]))));
    const char *keys[] = {openai_key, claude_key};
    if (!valid_key(keys[0]) || !valid_key(keys[1])) {
        gtk_label_set_text(GTK_LABEL(settings->status), "Enter an API key without spaces or line breaks.");
        return;
    }
    for (int provider = 0; provider < 2; ++provider) {
        if (!*keys[provider]) continue;
        const char *name = provider_name(provider);
        char *description = g_strdup_printf("Rephrase %s API key", name);
        gboolean stored = secret_password_store_sync(&key_schema, SECRET_COLLECTION_DEFAULT, description,
            keys[provider], NULL, NULL, "provider", name, NULL);
        g_free(description);
        if (!stored) {
            gtk_label_set_text(GTK_LABEL(settings->status),
                "Couldn’t save the key. Check that the system keyring is running and unlocked.");
            return;
        }
        refresh_key(settings, provider);
    }

    Preferences values = {
        .provider = (int)gtk_drop_down_get_selected(settings->provider),
        .count = 1 + (int)gtk_drop_down_get_selected(settings->count),
        .tone = settings->app->preferences.tone,
    };
    if (!save_preferences(values)) {
        gtk_label_set_text(GTK_LABEL(settings->status), "Couldn’t save your preferences.");
        return;
    }
    settings->app->preferences = values;
    if (!settings->app->busy) ready_status(settings->app);
    gtk_window_destroy(settings->window);
}

static void remove_key(GtkButton *button, Settings *settings) {
    int provider = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "provider"));
    GError *error = NULL;
    secret_password_clear_sync(&key_schema, NULL, &error, "provider", provider_name(provider), NULL);
    gtk_label_set_text(GTK_LABEL(settings->status), error ? "Couldn’t remove the key from the system keyring." : "API key removed.");
    if (!error) refresh_key(settings, provider);
    g_clear_error(&error);
}

static void show_settings(GSimpleAction *action, GVariant *parameter, gpointer data) {
    (void)action;
    (void)parameter;
    App *app = data;
    Settings *settings = g_new0(Settings, 1);
    settings->app = app;
    settings->window = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(settings->window, "Settings");
    gtk_window_set_transient_for(settings->window, GTK_WINDOW(app->window));
    gtk_window_set_destroy_with_parent(settings->window, TRUE);
    gtk_window_set_modal(settings->window, TRUE);
    gtk_window_set_default_size(settings->window, 500, -1);
    g_object_set_data_full(G_OBJECT(settings->window), "settings", settings, g_free);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 12);
    gtk_widget_set_margin_start(grid, 20);
    gtk_widget_set_margin_end(grid, 20);
    gtk_widget_set_margin_top(grid, 20);
    gtk_widget_set_margin_bottom(grid, 20);
    gtk_window_set_child(settings->window, grid);

    const char *providers[] = {"OpenAI", "Claude", NULL};
    const char *counts[] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "10", NULL};
    settings->provider = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(providers));
    settings->count = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(counts));
    gtk_drop_down_set_selected(settings->provider, (guint)app->preferences.provider);
    gtk_drop_down_set_selected(settings->count, (guint)(app->preferences.count - 1));
    accessible_label(GTK_WIDGET(settings->provider), "API provider");
    accessible_label(GTK_WIDGET(settings->count), "Rewrites per request");
    gtk_grid_attach(GTK_GRID(grid), label("API provider"), 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), GTK_WIDGET(settings->provider), 1, 0, 2, 1);
    gtk_grid_attach(GTK_GRID(grid), label("Rewrites per request"), 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), GTK_WIDGET(settings->count), 1, 1, 2, 1);

    for (int provider = 0; provider < 2; ++provider) {
        char *title = g_strdup_printf("%s API key", provider_name(provider));
        settings->keys[provider] = gtk_password_entry_new();
        settings->saved[provider] = label("");
        gtk_widget_add_css_class(settings->saved[provider], "dim-label");
        accessible_label(settings->keys[provider], title);
        gtk_widget_set_hexpand(settings->keys[provider], TRUE);
        GtkWidget *remove = gtk_button_new_with_label("Remove");
        g_object_set_data(G_OBJECT(remove), "provider", GINT_TO_POINTER(provider));
        g_signal_connect(remove, "clicked", G_CALLBACK(remove_key), settings);
        const int row = 2 + 2 * provider;
        gtk_grid_attach(GTK_GRID(grid), label(title), 0, row, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), settings->keys[provider], 1, row, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), remove, 2, row, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), settings->saved[provider], 1, row + 1, 2, 1);
        refresh_key(settings, provider);
        g_free(title);
    }

    settings->status = label("API keys are stored in your system keyring.");
    gtk_label_set_wrap(GTK_LABEL(settings->status), TRUE);
    gtk_grid_attach(GTK_GRID(grid), settings->status, 0, 6, 3, 1);
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(actions, GTK_ALIGN_END);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    GtkWidget *save = gtk_button_new_with_label("Save");
    gtk_widget_add_css_class(save, "suggested-action");
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_destroy), settings->window);
    g_signal_connect(save, "clicked", G_CALLBACK(save_settings), settings);
    gtk_box_append(GTK_BOX(actions), cancel);
    gtk_box_append(GTK_BOX(actions), save);
    gtk_grid_attach(GTK_GRID(grid), actions, 0, 7, 3, 1);
    gtk_window_present(settings->window);
}

static gboolean close_window(GtkWindow *window, App *app) {
    (void)window;
    app->closing = TRUE;
    return FALSE;
}

static void activate(GtkApplication *application, gpointer data) {
    (void)data;
    GtkWindow *existing = gtk_application_get_active_window(application);
    if (existing) {
        gtk_window_present(existing);
        return;
    }

    App *app = g_new0(App, 1);
    app->preferences = load_preferences();
    app->window = gtk_application_window_new(application);
    g_object_set_data_full(G_OBJECT(app->window), "app", app, g_free);
    g_signal_connect(app->window, "close-request", G_CALLBACK(close_window), app);
    gtk_window_set_title(GTK_WINDOW(app->window), "Rephrase");
    gtk_window_set_default_size(GTK_WINDOW(app->window), 660, 550);
    const GActionEntry actions[] = {
        {.name = "rewrite", .activate = start_rewrite},
        {.name = "settings", .activate = show_settings},
    };
    g_action_map_add_action_entries(G_ACTION_MAP(app->window), actions, G_N_ELEMENTS(actions), app);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(root, 22);
    gtk_widget_set_margin_end(root, 22);
    gtk_widget_set_margin_top(root, 20);
    gtk_widget_set_margin_bottom(root, 20);
    gtk_window_set_child(GTK_WINDOW(app->window), root);

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *original = label("Original");
    gtk_widget_add_css_class(original, "title-2");
    gtk_widget_set_hexpand(original, TRUE);
    GtkWidget *settings = gtk_button_new_with_label("Settings…");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(settings), "win.settings");
    gtk_box_append(GTK_BOX(header), original);
    gtk_box_append(GTK_BOX(header), settings);
    gtk_box_append(GTK_BOX(root), header);

    app->editor = gtk_text_view_new();
    accessible_label(app->editor, "Original");
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(app->editor), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(app->editor), FALSE);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(app->editor), 9);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(app->editor), 9);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(app->editor), 7);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(app->editor), 7);
    app->editor_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(app->editor_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_has_frame(GTK_SCROLLED_WINDOW(app->editor_scroll), TRUE);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(app->editor_scroll), 36);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(app->editor_scroll), app->editor);
    GtkWidget *overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), app->editor_scroll);
    GtkWidget *size_monitor = gtk_drawing_area_new();
    gtk_widget_set_can_target(size_monitor, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), size_monitor);
    g_signal_connect(size_monitor, "resize", G_CALLBACK(editor_width_changed), app);
    gtk_box_append(GTK_BOX(root), overlay);

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *tone_group = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(tone_group, "linked");
    GtkToggleButton *first = NULL;
    for (guint index = 0; index < G_N_ELEMENTS(tones); ++index) {
        GtkWidget *button = gtk_toggle_button_new_with_label(tones[index]);
        if (!first) first = GTK_TOGGLE_BUTTON(button);
        else gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button), first);
        if ((int)index == app->preferences.tone) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), TRUE);
        g_object_set_data(G_OBJECT(button), "tone", GUINT_TO_POINTER(index));
        g_signal_connect(button, "toggled", G_CALLBACK(choose_tone), app);
        gtk_box_append(GTK_BOX(tone_group), button);
    }
    GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    app->rewrite = gtk_button_new_with_label("Rephrase");
    gtk_widget_add_css_class(app->rewrite, "suggested-action");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(app->rewrite), "win.rewrite");
    gtk_widget_set_sensitive(app->rewrite, FALSE);
    gtk_box_append(GTK_BOX(row), tone_group);
    gtk_box_append(GTK_BOX(row), spacer);
    gtk_box_append(GTK_BOX(row), app->rewrite);
    gtk_box_append(GTK_BOX(root), row);

    GtkWidget *results_title = label("Rewrites");
    gtk_widget_add_css_class(results_title, "title-3");
    gtk_widget_set_margin_top(results_title, 8);
    gtk_box_append(GTK_BOX(root), results_title);
    app->status = label("");
    gtk_label_set_wrap(GTK_LABEL(app->status), TRUE);
    gtk_widget_add_css_class(app->status, "dim-label");
    gtk_box_append(GTK_BOX(root), app->status);

    app->results = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    app->results_scroll = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(app->results_scroll, TRUE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(app->results_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(app->results_scroll), app->results);
    gtk_box_append(GTK_BOX(root), app->results_scroll);

    g_signal_connect(gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->editor)), "changed", G_CALLBACK(editor_changed), app);
    ready_status(app);
    gtk_window_present(GTK_WINDOW(app->window));
    gtk_widget_grab_focus(app->editor);
}

int rephrase_run(void) {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return 1;
    GtkApplication *application = gtk_application_new("com.thewritingapp.Rephrase", G_APPLICATION_DEFAULT_FLAGS);
    const char *rewrite_keys[] = {"<Primary>Return", NULL};
    const char *settings_keys[] = {"<Primary>comma", NULL};
    gtk_application_set_accels_for_action(application, "win.rewrite", rewrite_keys);
    gtk_application_set_accels_for_action(application, "win.settings", settings_keys);
    g_signal_connect(application, "activate", G_CALLBACK(activate), NULL);
    int status = g_application_run(G_APPLICATION(application), 0, NULL);
    g_object_unref(application);
    return status;
}
