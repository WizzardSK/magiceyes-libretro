/* Samsung Orsay Common.API.Widget: the app manager's calls, done here as a browser can */
var Common = window.Common || {}; Common.API = Common.API || {};
Common.API.Widget = function () {};
Common.API.Widget.prototype = {
  sendReadyEvent: function () {}, sendExitEvent: function () { window.close(); }, sendReturnEvent: function () { history.back(); },
  putInnerHTML: function (el, html) { if (el) el.innerHTML = html; }, blockNavigation: function (e) { if (e && e.preventDefault) e.preventDefault(); },
  setSearchBar: function () {}, checkSearchBar: function () {}, runSearchWidget: function () {}
};
window.alert = function (m) { console.log('[alert] ' + m); };   /* the TV's alert() is its debug log */
/* curWidget: the running app (its id names its folder in the TV's common storage) */
var curWidget = window.curWidget || { id: (document.title || 'orsay').replace(/\W+/g, '_'), name: document.title,
  width: 960, height: 540, onWidgetEvent: null, setPreference: function (k, v) { localStorage.setItem('pref:' + k, v); },
  getPreference: function (k) { return localStorage.getItem('pref:' + k); } };
/* FileSystem: the TV's common storage, kept in localStorage (one key per file) */
function FileSystem() {}
FileSystem.prototype = {
  isValidCommonPath: function (p) { return localStorage.getItem('dir:' + p) ? 1 : 0; },
  createCommonDir: function (p) { localStorage.setItem('dir:' + p, '1'); return 1; },
  deleteCommonDir: function (p) { localStorage.removeItem('dir:' + p); return 1; },
  openCommonFile: function (p, mode) {
    var key = 'file:' + p, data = localStorage.getItem(key);
    if (data === null && mode.indexOf('r') === 0 && mode.indexOf('+') < 0) return null;
    if (mode.indexOf('w') === 0 || data === null) data = '';
    var pos = 0, self = { path: key,
      readLine: function () { if (pos >= data.length) return null; var e = data.indexOf('\n', pos); if (e < 0) e = data.length; var l = data.substring(pos, e); pos = e + 1; return l; },
      readAll: function () { var r = data.substring(pos); pos = data.length; return r; },
      writeLine: function (s) { data += s + '\n'; localStorage.setItem(key, data); return 1; },
      writeAll: function (s) { data += s; localStorage.setItem(key, data); return 1; } };
    return self;
  },
  closeCommonFile: function () { return 1; },
  deleteCommonFile: function (p) { localStorage.removeItem('file:' + p); return 1; },
  readDir: function () { return []; }
};
