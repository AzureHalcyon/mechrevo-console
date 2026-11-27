// SPDX-License-Identifier: GPL-2.0-only
/*
 * tray.c - StatusNotifierItem tray icon (GNOME needs the AppIndicator
 * extension, which Ubuntu ships and enables by default).
 *
 * The icon shows the current performance mode; clicking it opens a DBusMenu
 * with the three modes, "显示页面" and "退出".  Unlike the Windows console this
 * is the panel process only: quitting it leaves mechrevo-ectl (the root
 * service) running, so the hardware keys keep working.
 */
#include <stdio.h>
#include <string.h>

#include <gio/gio.h>

#include "tray.h"

#define SNI_PATH	"/StatusNotifierItem"
#define MENU_PATH	"/MenuBar"
#define SNI_IFACE	"org.kde.StatusNotifierItem"
#define MENU_IFACE	"com.canonical.dbusmenu"
#define WATCHER_NAME	"org.kde.StatusNotifierWatcher"
#define WATCHER_PATH	"/StatusNotifierWatcher"
#define OWN_NAME	"io.github.azurehalcyon.Mechrevo.Panel"

#define ID_OFFICE	1
#define ID_BALANCED	2
#define ID_TURBO	3
#define ID_SEP1		4
#define ID_SHOW		10
#define ID_SEP2		11
#define ID_QUIT		20

static const char *sni_xml =
	"<node>"
	"  <interface name='" SNI_IFACE "'>"
	"    <property name='Category' type='s' access='read'/>"
	"    <property name='Id' type='s' access='read'/>"
	"    <property name='Title' type='s' access='read'/>"
	"    <property name='Status' type='s' access='read'/>"
	"    <property name='WindowId' type='u' access='read'/>"
	"    <property name='IconName' type='s' access='read'/>"
	"    <property name='IconPixmap' type='a(iiay)' access='read'/>"
	"    <property name='OverlayIconName' type='s' access='read'/>"
	"    <property name='OverlayIconPixmap' type='a(iiay)' access='read'/>"
	"    <property name='AttentionIconName' type='s' access='read'/>"
	"    <property name='AttentionIconPixmap' type='a(iiay)' access='read'/>"
	"    <property name='AttentionMovieName' type='s' access='read'/>"
	"    <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
	"    <property name='ItemIsMenu' type='b' access='read'/>"
	"    <property name='Menu' type='o' access='read'/>"
	"    <method name='ContextMenu'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
	"    <method name='Activate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
	"    <method name='SecondaryActivate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
	"    <method name='Scroll'><arg type='i' direction='in'/><arg type='s' direction='in'/></method>"
	"    <signal name='NewTitle'/>"
	"    <signal name='NewIcon'/>"
	"    <signal name='NewToolTip'/>"
	"    <signal name='NewStatus'><arg type='s'/></signal>"
	"  </interface>"
	"</node>";

static const char *menu_xml =
	"<node>"
	"  <interface name='" MENU_IFACE "'>"
	"    <property name='Version' type='u' access='read'/>"
	"    <property name='TextDirection' type='s' access='read'/>"
	"    <property name='Status' type='s' access='read'/>"
	"    <property name='IconThemePath' type='as' access='read'/>"
	"    <method name='GetLayout'>"
	"      <arg type='i' direction='in'/><arg type='i' direction='in'/>"
	"      <arg type='as' direction='in'/>"
	"      <arg type='u' direction='out'/><arg type='(ia{sv}av)' direction='out'/>"
	"    </method>"
	"    <method name='GetGroupProperties'>"
	"      <arg type='ai' direction='in'/><arg type='as' direction='in'/>"
	"      <arg type='a(ia{sv})' direction='out'/>"
	"    </method>"
	"    <method name='GetProperty'>"
	"      <arg type='i' direction='in'/><arg type='s' direction='in'/>"
	"      <arg type='v' direction='out'/>"
	"    </method>"
	"    <method name='Event'>"
	"      <arg type='i' direction='in'/><arg type='s' direction='in'/>"
	"      <arg type='v' direction='in'/><arg type='u' direction='in'/>"
	"    </method>"
	"    <method name='EventGroup'>"
	"      <arg type='a(isvu)' direction='in'/><arg type='ai' direction='out'/>"
	"    </method>"
	"    <method name='AboutToShow'><arg type='i' direction='in'/><arg type='b' direction='out'/></method>"
	"    <method name='AboutToShowGroup'>"
	"      <arg type='ai' direction='in'/><arg type='ai' direction='out'/><arg type='ai' direction='out'/>"
	"    </method>"
	"    <signal name='ItemsPropertiesUpdated'>"
	"      <arg type='a(ia{sv})'/><arg type='a(ias)'/>"
	"    </signal>"
	"    <signal name='LayoutUpdated'><arg type='u'/><arg type='i'/></signal>"
	"    <signal name='ItemActivationRequested'><arg type='i'/><arg type='u'/></signal>"
	"  </interface>"
	"</node>";

static struct {
	GDBusConnection *bus;
	guint sni_reg, menu_reg;
	guint owner_id;
	guint watcher_sub;
	char mode[16];
	guint revision;
	gboolean ready;		/* we own the well-known name */
	gboolean registered;	/* the watcher knows about the item */
	guint retry_id;
	const struct tray_ops *ops;
} tray;

static void icon_name(char *buf, size_t len)
{
	snprintf(buf, len, "mechrevo-mode-%s", tray.mode);
}

static void emit_icon_changed(void)
{
	GVariantBuilder props;
	char name[48];

	if (!tray.bus)
		return;
	icon_name(name, sizeof(name));
	g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&props, "{sv}", "IconName", g_variant_new_string(name));
	g_dbus_connection_emit_signal(tray.bus, NULL, SNI_PATH,
				      "org.freedesktop.DBus.Properties",
				      "PropertiesChanged",
				      g_variant_new("(sa{sv}as)", SNI_IFACE,
						    &props, NULL), NULL);
	g_dbus_connection_emit_signal(tray.bus, NULL, SNI_PATH, SNI_IFACE,
				      "NewIcon", NULL, NULL);
}

static void emit_layout_changed(void)
{
	if (!tray.bus)
		return;
	tray.revision++;
	g_dbus_connection_emit_signal(tray.bus, NULL, MENU_PATH, MENU_IFACE,
				      "LayoutUpdated",
				      g_variant_new("(ui)", tray.revision, 0), NULL);
}

void tray_set_mode(const char *mode)
{
	if (!mode || !*mode)
		return;
	if (!strcmp(mode, tray.mode))
		return;
	snprintf(tray.mode, sizeof(tray.mode), "%s", mode);
	emit_icon_changed();
	emit_layout_changed();
}

/* ------------------------------------------------------------- menu items */
/* One place builds the properties, so GetLayout, GetGroupProperties and
 * GetProperty can never disagree (Ubuntu's indicator client re-reads labels
 * through GetGroupProperties). */
static const char *label_for(int id)
{
	switch (id) {
	case ID_OFFICE:		return "办公模式";
	case ID_BALANCED:	return "均衡模式";
	case ID_TURBO:		return "狂暴模式";
	case ID_SHOW:		return "显示页面";
	case ID_QUIT:		return "退出";
	default:		return NULL;
	}
}

static int toggle_state_for(int id)
{
	if (id == ID_OFFICE)
		return !strcmp(tray.mode, "office");
	if (id == ID_BALANCED)
		return !strcmp(tray.mode, "balanced");
	if (id == ID_TURBO)
		return !strcmp(tray.mode, "turbo");
	return -1;
}

static gboolean is_separator(int id)
{
	return id == ID_SEP1 || id == ID_SEP2;
}

static void add_item_props(int id, GVariantBuilder *props)
{
	const char *label = label_for(id);
	int toggle = toggle_state_for(id);

	g_variant_builder_add(props, "{sv}", "visible", g_variant_new_boolean(TRUE));
	g_variant_builder_add(props, "{sv}", "enabled", g_variant_new_boolean(TRUE));
	if (id == 0) {
		g_variant_builder_add(props, "{sv}", "children-display",
				      g_variant_new_string("submenu"));
		return;
	}
	if (is_separator(id)) {
		g_variant_builder_add(props, "{sv}", "type",
				      g_variant_new_string("separator"));
		return;
	}
	g_variant_builder_add(props, "{sv}", "label", g_variant_new_string(label));
	if (toggle >= 0) {
		g_variant_builder_add(props, "{sv}", "toggle-type",
				      g_variant_new_string("radio"));
		g_variant_builder_add(props, "{sv}", "toggle-state",
				      g_variant_new_int32(toggle));
	}
}

static GVariant *layout_item(int id)
{
	GVariantBuilder props, kids;

	g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
	add_item_props(id, &props);
	g_variant_builder_init(&kids, G_VARIANT_TYPE("av"));
	return g_variant_new("(i@a{sv}@av)", id, g_variant_builder_end(&props),
			     g_variant_builder_end(&kids));
}

static GVariant *build_root_layout(void)
{
	const int ids[] = { ID_OFFICE, ID_BALANCED, ID_TURBO, ID_SEP1,
			    ID_SHOW, ID_SEP2, ID_QUIT };
	GVariantBuilder props, kids;

	g_variant_builder_init(&kids, G_VARIANT_TYPE("av"));
	for (size_t i = 0; i < G_N_ELEMENTS(ids); i++)
		g_variant_builder_add_value(&kids,
					    g_variant_new_variant(layout_item(ids[i])));

	g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
	add_item_props(0, &props);
	return g_variant_new("(i@a{sv}@av)", 0, g_variant_builder_end(&props),
			     g_variant_builder_end(&kids));
}

/* --------------------------------------------------------------- SNI props */

static GVariant *sni_property(const char *name)
{
	if (!strcmp(name, "Category"))
		return g_variant_new_string("ApplicationStatus");
	if (!strcmp(name, "Id"))
		return g_variant_new_string("mechrevo-panel");
	if (!strcmp(name, "Title"))
		return g_variant_new_string("机械革命控制台");
	if (!strcmp(name, "Status"))
		return g_variant_new_string("Active");
	if (!strcmp(name, "WindowId"))
		return g_variant_new_uint32(0);
	if (!strcmp(name, "IconName")) {
		char buf[48];

		icon_name(buf, sizeof(buf));
		return g_variant_new_string(buf);
	}
	if (!strcmp(name, "IconPixmap") || !strcmp(name, "OverlayIconPixmap") ||
	    !strcmp(name, "AttentionIconPixmap"))
		return g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0);
	if (!strcmp(name, "OverlayIconName") || !strcmp(name, "AttentionIconName") ||
	    !strcmp(name, "AttentionMovieName"))
		return g_variant_new_string("");
	if (!strcmp(name, "ToolTip"))
		return g_variant_new("(s@a(iiay)ss)", "",
				     g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0),
				     "机械革命控制台", "");
	if (!strcmp(name, "ItemIsMenu"))
		return g_variant_new_boolean(TRUE);
	if (!strcmp(name, "Menu"))
		return g_variant_new_object_path(MENU_PATH);
	return NULL;
}

static GVariant *on_get_property(GDBusConnection *conn, const char *sender,
				 const char *path, const char *iface,
				 const char *prop, GError **error, gpointer data)
{
	(void)conn; (void)sender; (void)path; (void)data;

	if (!strcmp(iface, SNI_IFACE)) {
		GVariant *value = sni_property(prop);

		if (value)
			return value;
	} else if (!strcmp(iface, MENU_IFACE)) {
		if (!strcmp(prop, "Version"))
			return g_variant_new_uint32(3);
		if (!strcmp(prop, "TextDirection"))
			return g_variant_new_string("ltr");
		if (!strcmp(prop, "Status"))
			return g_variant_new_string("normal");
		if (!strcmp(prop, "IconThemePath"))
			return g_variant_new_strv(NULL, 0);
	}
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "unknown property %s", prop);
	return NULL;
}

/* ------------------------------------------------------------- actions */

static void do_action(int id)
{
	switch (id) {
	case ID_OFFICE:
	case ID_BALANCED:
	case ID_TURBO:
		if (tray.ops && tray.ops->set_mode)
			tray.ops->set_mode(id == ID_OFFICE ? "office" :
					   id == ID_BALANCED ? "balanced" : "turbo",
					   tray.ops->userdata);
		break;
	case ID_SHOW:
		if (tray.ops && tray.ops->show_window)
			tray.ops->show_window(tray.ops->userdata);
		break;
	case ID_QUIT:
		if (tray.ops && tray.ops->quit)
			tray.ops->quit(tray.ops->userdata);
		break;
	default:
		break;
	}
}

static void on_sni_method(GDBusConnection *conn, const char *sender,
			  const char *path, const char *iface, const char *member,
			  GVariant *params, GDBusMethodInvocation *inv, gpointer data)
{
	(void)conn; (void)sender; (void)path; (void)iface; (void)params; (void)data;

	if (!strcmp(member, "Activate") || !strcmp(member, "SecondaryActivate")) {
		if (tray.ops && tray.ops->show_window)
			tray.ops->show_window(tray.ops->userdata);
	}
	/* ContextMenu / Scroll need no action: the extension shows our menu */
	g_dbus_method_invocation_return_value(inv, NULL);
}

static void on_menu_method(GDBusConnection *conn, const char *sender,
			   const char *path, const char *iface, const char *member,
			   GVariant *params, GDBusMethodInvocation *inv, gpointer data)
{
	(void)conn; (void)sender; (void)path; (void)iface; (void)data;

	if (!strcmp(member, "GetLayout")) {
		gint parent = 0, depth = 0;
		GVariant *names = NULL;

		g_variant_get(params, "(ii@as)", &parent, &depth, &names);
		g_variant_unref(names);
		g_dbus_method_invocation_return_value(inv,
			g_variant_new("(u@(ia{sv}av))", tray.revision, build_root_layout()));
	} else if (!strcmp(member, "GetGroupProperties")) {
		GVariant *ids = NULL, *names = NULL;
		GVariantBuilder out;

		g_variant_get(params, "(@ai@as)", &ids, &names);
		g_variant_unref(names);
		g_variant_builder_init(&out, G_VARIANT_TYPE("a(ia{sv})"));
		for (size_t i = 0; i < g_variant_n_children(ids); i++) {
			GVariantBuilder props;
			gint id = 0;

			g_variant_get_child(ids, i, "i", &id);
			g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
			add_item_props(id, &props);
			g_variant_builder_add(&out, "(ia{sv})", id, &props);
		}
		g_variant_unref(ids);
		g_dbus_method_invocation_return_value(inv, g_variant_new("(a(ia{sv}))", &out));
	} else if (!strcmp(member, "GetProperty")) {
		gint id = 0;
		const char *name = NULL;
		GVariantBuilder props;
		GVariant *value = NULL;

		g_variant_get(params, "(i&s)", &id, &name);
		g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
		add_item_props(id, &props);
		{
			GVariant *dict = g_variant_builder_end(&props);
			GVariantIter iter;
			const char *key;
			GVariant *v;

			g_variant_iter_init(&iter, dict);
			while (g_variant_iter_next(&iter, "{&sv}", &key, &v)) {
				if (!strcmp(key, name)) {
					value = g_variant_ref_sink(v);
					break;
				}
				g_variant_unref(v);
			}
			g_variant_unref(dict);
		}
		if (value)
			g_dbus_method_invocation_return_value(inv,
				g_variant_new("(v)", value));
		else
			g_dbus_method_invocation_return_value(inv,
				g_variant_new("(v)", g_variant_new_int32(0)));
	} else if (!strcmp(member, "Event")) {
		gint id = 0;
		const char *event = NULL;
		GVariant *payload = NULL;
		guint timestamp = 0;

		g_variant_get(params, "(i&s@vu)", &id, &event, &payload, &timestamp);
		g_variant_unref(payload);
		if (!strcmp(event, "clicked"))
			do_action(id);
		g_dbus_method_invocation_return_value(inv, NULL);
	} else if (!strcmp(member, "EventGroup")) {
		GVariantIter *iter = NULL;
		gint id;
		const char *event;
		GVariant *payload;
		guint timestamp;

		g_variant_get(params, "(a(isvu))", &iter);
		while (g_variant_iter_next(iter, "(i&s@vu)", &id, &event, &payload, &timestamp)) {
			g_variant_unref(payload);
			if (!strcmp(event, "clicked"))
				do_action(id);
		}
		g_variant_iter_free(iter);
		g_dbus_method_invocation_return_value(inv, g_variant_new("(ai)", NULL));
	} else if (!strcmp(member, "AboutToShow")) {
		g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", FALSE));
	} else if (!strcmp(member, "AboutToShowGroup")) {
		g_dbus_method_invocation_return_value(inv,
			g_variant_new("(aiai)", NULL, NULL));
	} else {
		g_dbus_method_invocation_return_dbus_error(inv,
			"org.freedesktop.DBus.Error.UnknownMethod", member);
	}
}

/* ------------------------------------------------------------- registration */

static gboolean on_retry(gpointer data);

static gboolean register_item(void)
{
	GError *error = NULL;
	GVariant *reply;

	if (!tray.ready || !tray.bus)
		return FALSE;
	reply = g_dbus_connection_call_sync(tray.bus, WATCHER_NAME, WATCHER_PATH,
					    WATCHER_NAME, "RegisterStatusNotifierItem",
					    g_variant_new("(s)", OWN_NAME),
					    NULL, G_DBUS_CALL_FLAGS_NONE, 2000,
					    NULL, &error);
	if (!reply) {
		fprintf(stderr, "tray: watcher registration failed: %s\n",
			error ? error->message : "?");
		g_clear_error(&error);
		return FALSE;
	}
	g_variant_unref(reply);
	tray.registered = TRUE;
	if (tray.retry_id) {
		g_source_remove(tray.retry_id);
		tray.retry_id = 0;
	}
	return TRUE;
}

static gboolean on_retry(gpointer data)
{
	(void)data;
	if (register_item()) {
		tray.retry_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void on_watcher_owner_changed(GDBusConnection *conn, const char *sender,
				     const char *path, const char *iface,
				     const char *member, GVariant *params,
				     gpointer data)
{
	const char *name, *old_owner, *new_owner;

	(void)conn; (void)sender; (void)path; (void)iface; (void)member; (void)data;
	g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
	if (strcmp(name, WATCHER_NAME) || !strcmp(old_owner, new_owner))
		return;

	if (!*new_owner) {
		/* the host (appindicator extension) went away: stop claiming that a
		 * tray exists, otherwise closing the window hides it somewhere the
		 * user can never reach */
		tray.registered = FALSE;
		if (tray.retry_id) {
			g_source_remove(tray.retry_id);
			tray.retry_id = 0;
		}
		return;
	}

	if (!register_item() && !tray.retry_id)
		tray.retry_id = g_timeout_add(2000, on_retry, NULL);
}

static void on_name_acquired(GDBusConnection *conn, const char *name, gpointer data)
{
	(void)conn; (void)data;
	fprintf(stderr, "tray: owning %s\n", name);
	tray.ready = TRUE;
	if (!register_item() && !tray.retry_id)
		tray.retry_id = g_timeout_add(2000, on_retry, NULL);
}

gboolean tray_init(const struct tray_ops *ops)
{
	static const GDBusInterfaceVTable sni_vtable = {
		on_sni_method, on_get_property, NULL, { 0, 0, 0, 0 },
	};
	static const GDBusInterfaceVTable menu_vtable = {
		on_menu_method, on_get_property, NULL, { 0, 0, 0, 0 },
	};
	GDBusNodeInfo *sni_info, *menu_info;
	GError *error = NULL;

	tray.ops = ops;
	tray.bus = ops->bus;
	snprintf(tray.mode, sizeof(tray.mode), "balanced");

	sni_info = g_dbus_node_info_new_for_xml(sni_xml, &error);
	menu_info = g_dbus_node_info_new_for_xml(menu_xml, &error);
	if (!sni_info || !menu_info) {
		fprintf(stderr, "tray: bad introspection: %s\n",
			error ? error->message : "?");
		g_clear_error(&error);
		return FALSE;
	}

	tray.sni_reg = g_dbus_connection_register_object(tray.bus, SNI_PATH,
							 sni_info->interfaces[0],
							 &sni_vtable, NULL, NULL, &error);
	tray.menu_reg = g_dbus_connection_register_object(tray.bus, MENU_PATH,
							  menu_info->interfaces[0],
							  &menu_vtable, NULL, NULL, &error);
	g_dbus_node_info_unref(sni_info);
	g_dbus_node_info_unref(menu_info);
	if (!tray.sni_reg || !tray.menu_reg) {
		fprintf(stderr, "tray: cannot export objects: %s\n",
			error ? error->message : "?");
		g_clear_error(&error);
		return FALSE;
	}

	tray.owner_id = g_bus_own_name_on_connection(tray.bus, OWN_NAME,
						     G_BUS_NAME_OWNER_FLAGS_NONE,
						     on_name_acquired, NULL, NULL, NULL);
	tray.watcher_sub = g_dbus_connection_signal_subscribe(tray.bus,
		"org.freedesktop.DBus", "org.freedesktop.DBus",
		"NameOwnerChanged", "/org/freedesktop/DBus", NULL,
		G_DBUS_SIGNAL_FLAGS_NONE, on_watcher_owner_changed, NULL, NULL);
	return TRUE;
}

gboolean tray_ready(void)
{
	return tray.registered;
}

void tray_shutdown(void)
{
	if (tray.retry_id) {
		g_source_remove(tray.retry_id);
		tray.retry_id = 0;
	}
	if (tray.watcher_sub)
		g_dbus_connection_signal_unsubscribe(tray.bus, tray.watcher_sub);
	if (tray.owner_id)
		g_bus_unown_name(tray.owner_id);
	if (tray.sni_reg)
		g_dbus_connection_unregister_object(tray.bus, tray.sni_reg);
	if (tray.menu_reg)
		g_dbus_connection_unregister_object(tray.bus, tray.menu_reg);
	tray.bus = NULL;
	tray.ready = FALSE;
	tray.registered = FALSE;
}
