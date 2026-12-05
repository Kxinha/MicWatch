#!/usr/bin/python3 -I
"""A minimal StatusNotifierWatcher + host for the sandbox bus.

    python3 -I tests/fakehost.py COUNTER_FILE

Acts like the Plasma panel: on every New* signal from a registered item it
reads all item properties again (GetAll), so the item does the same work it
does under plasmashell. Once a second it writes "refreshes bytes items" to
COUNTER_FILE.
"""
import sys

from gi.repository import Gio, GLib

XML = """
<node><interface name="org.kde.StatusNotifierWatcher">
 <method name="RegisterStatusNotifierItem"><arg type="s" direction="in"/></method>
 <method name="RegisterStatusNotifierHost"><arg type="s" direction="in"/></method>
 <property name="RegisteredStatusNotifierItems" type="as" access="read"/>
 <property name="IsStatusNotifierHostRegistered" type="b" access="read"/>
 <property name="ProtocolVersion" type="i" access="read"/>
 <signal name="StatusNotifierItemRegistered"><arg type="s"/></signal>
 <signal name="StatusNotifierHostRegistered"/>
</interface></node>"""

out = sys.argv[1]
items = []
count = {"refresh": 0, "bytes": 0}
bus = Gio.bus_get_sync(Gio.BusType.SESSION)


def dump():
    with open(out, "w") as f:
        f.write(f"{count['refresh']} {count['bytes']} {' '.join(items)}\n")
    return True


def refresh(service, path):
    def done(conn, res):
        try:
            v = conn.call_finish(res)
            count["refresh"] += 1
            count["bytes"] += len(v.get_data_as_bytes().get_data())
        except GLib.Error:
            pass

    bus.call(service, path, "org.freedesktop.DBus.Properties", "GetAll",
             GLib.Variant("(s)", ("org.kde.StatusNotifierItem",)), None,
             Gio.DBusCallFlags.NONE, -1, None, done)


def on_signal(conn, sender, path, iface, member, params, data):
    if member.startswith("New"):
        refresh(sender, path)


def method(conn, sender, path, iface, name, params, inv):
    if name == "RegisterStatusNotifierItem":
        arg = params.unpack()[0]
        service, ipath = (sender, arg) if arg.startswith("/") else (arg, "/StatusNotifierItem")
        items.append(service + ipath)
        conn.signal_subscribe(None, "org.kde.StatusNotifierItem", None, ipath, None,
                              Gio.DBusSignalFlags.NONE, on_signal, None)
        refresh(service, ipath)
        conn.emit_signal(None, "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
                         "StatusNotifierItemRegistered", GLib.Variant("(s)", (service + ipath,)))
    inv.return_value(None)


def prop(conn, sender, path, iface, name):
    return {"RegisteredStatusNotifierItems": GLib.Variant("as", items),
            "IsStatusNotifierHostRegistered": GLib.Variant("b", True),
            "ProtocolVersion": GLib.Variant("i", 0)}[name]


node = Gio.DBusNodeInfo.new_for_xml(XML)
bus.register_object("/StatusNotifierWatcher", node.interfaces[0], method, prop, None)
Gio.bus_own_name_on_connection(bus, "org.kde.StatusNotifierWatcher", Gio.BusNameOwnerFlags.NONE, None, None)
Gio.bus_own_name_on_connection(bus, "org.kde.StatusNotifierHost-1", Gio.BusNameOwnerFlags.NONE, None, None)
dump()
GLib.timeout_add_seconds(1, dump)
GLib.MainLoop().run()
