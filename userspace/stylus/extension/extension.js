import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import Clutter from 'gi://Clutter';
import St from 'gi://St';

import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as PanelMenu from 'resource:///org/gnome/shell/ui/panelMenu.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';

const BUS_NAME = 'org.oplus.Pen';
const OBJ_PATH = '/org/oplus/Pen';
const IFACE = 'org.oplus.Pen';

const PenIndicator = GObject.registerClass(
class PenIndicator extends PanelMenu.Button {
    _init(ext) {
        super._init(0.0, 'OPPO Pen');

        this._ext = ext;
        this._battery = -1;
        this._connected = false;
        this._present = false;
        this._busy = false;

        const box = new St.BoxLayout({
            style_class: 'panel-status-indicators-box',
            y_align: Clutter.ActorAlign.CENTER,
        });
        this._icon = new St.Icon({
            icon_name: 'action-unavailable-symbolic',
            style_class: 'system-status-icon',
            icon_size: 16,
        });
        this._label = new St.Label({
            text: '',
            y_align: Clutter.ActorAlign.CENTER,
            style_class: 'oplus-pen-label',
        });
        box.add_child(this._icon);
        box.add_child(this._label);
        this.add_child(box);

        this._statusItem = new PopupMenu.PopupMenuItem('正在读取…', {reactive: false});
        this.menu.addMenuItem(this._statusItem);

        this._batteryItem = new PopupMenu.PopupMenuItem('电量：—', {reactive: false});
        this.menu.addMenuItem(this._batteryItem);

        this.menu.addMenuItem(new PopupMenu.PopupSeparatorMenuItem());

        const bindItem = new PopupMenu.PopupMenuItem('绑定侧键…');
        bindItem.connect('activate', () => {
            // the shell's PATH does not always contain ~/.local/bin
            const local = `${GLib.get_home_dir()}/.local/bin/oplus-pen-config`;
            const cmd = GLib.file_test(local, GLib.FileTest.IS_EXECUTABLE)
                ? local : 'oplus-pen-config';
            try {
                GLib.spawn_command_line_async(cmd);
            } catch (e) {
                console.error(e, 'failed to open oplus-pen-config');
            }
        });
        this.menu.addMenuItem(bindItem);

        const reconnectItem = new PopupMenu.PopupMenuItem('重新连接');
        reconnectItem.connect('activate', () => this._call('Reconnect', null, '()'));
        this.menu.addMenuItem(reconnectItem);

        const serviceItem = new PopupMenu.PopupMenuItem('启动后台服务');
        serviceItem.connect('activate', () => {
            try {
                GLib.spawn_command_line_async('systemctl --user start oplus-pen.service');
            } catch (e) {
                console.error(e, 'failed to start oplus-pen.service');
            }
        });
        this.menu.addMenuItem(serviceItem);

        this._refresh();
        this._timeout = GLib.timeout_add_seconds(GLib.PRIORITY_DEFAULT, 3, () => {
            this._refresh();
            return GLib.SOURCE_CONTINUE;
        });
    }

    _call(method, args, replyType) {
        Gio.DBus.session.call(BUS_NAME, OBJ_PATH, IFACE, method, args,
            replyType ? new GLib.VariantType(replyType) : null,
            Gio.DBusCallFlags.NONE, 1500, null,
            (bus, res) => {
                try {
                    const reply = bus.call_finish(res);
                    if (method === 'GetStatus') {
                        const [raw] = reply.deep_unpack();
                        this._applyStatus(JSON.parse(raw));
                    }
                } catch (e) {
                    this._applyStatus(null);
                }
            });
    }

    _refresh() {
        if (this._busy)
            return;
        this._busy = true;
        Gio.DBus.session.call(BUS_NAME, OBJ_PATH, IFACE, 'GetStatus', null,
            new GLib.VariantType('(s)'), Gio.DBusCallFlags.NONE, 1500, null,
            (bus, res) => {
                this._busy = false;
                try {
                    const [raw] = bus.call_finish(res).deep_unpack();
                    this._applyStatus(JSON.parse(raw));
                } catch (e) {
                    this._applyStatus(null);
                }
            });
    }

    _applyStatus(st) {
        if (!st) {
            this._connected = false;
            this._battery = -1;
            this._present = false;
            this._icon.icon_name = 'action-unavailable-symbolic';
            this._icon.set_style('opacity: 0.55');
            this._label.text = '';
            this._statusItem.label.text = '后台服务未运行';
            this._batteryItem.label.text = '电量：—';
            return;
        }
        this._connected = !!st.connected;
        this._battery = typeof st.battery === 'number' ? st.battery : -1;
        this._present = !!st.present;

        if (this._connected) {
            this._icon.icon_name = 'input-tablet-symbolic';
            this._icon.set_style('opacity: 1.0');
            this._label.text = this._battery >= 0 ? `${this._battery}%` : '';
        } else {
            this._icon.icon_name = 'action-unavailable-symbolic';
            this._icon.set_style('opacity: 0.55');
            this._label.text = '';
        }

        let text;
        if (this._connected)
            text = `已连接${this._battery >= 0 ? ` · 电量 ${this._battery}%` : ''}`;
        else
            text = '未连接';
        if (this._present)
            text += ' · 在充电座上';
        this._statusItem.label.text = text;
        this._batteryItem.label.text = `电量：${this._battery >= 0 ? this._battery + '%' : '—'}`;
    }

    destroy() {
        if (this._timeout) {
            GLib.source_remove(this._timeout);
            this._timeout = 0;
        }
        super.destroy();
    }
});

export default class OplusPenExtension extends Extension {
    enable() {
        this._indicator = new PenIndicator(this);
        Main.panel.addToStatusArea(this.uuid, this._indicator, 1, 'right');
    }

    disable() {
        this._indicator?.destroy();
        this._indicator = null;
    }
}