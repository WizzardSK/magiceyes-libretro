/* Samsung Orsay remote key codes, and the browser's keys turned into them */
var Common = window.Common || {}; Common.API = Common.API || {};
Common.API.TVKeyValue = function () {
  var k = { KEY_LEFT: 4, KEY_RIGHT: 5, KEY_UP: 29460, KEY_DOWN: 29461, KEY_ENTER: 29443, KEY_RETURN: 88,
    KEY_EXIT: 45, KEY_0: 17, KEY_1: 101, KEY_2: 98, KEY_3: 6, KEY_4: 8, KEY_5: 9, KEY_6: 10, KEY_7: 12,
    KEY_8: 13, KEY_9: 14, KEY_RED: 108, KEY_GREEN: 20, KEY_YELLOW: 21, KEY_BLUE: 22, KEY_PLAY: 71,
    KEY_PAUSE: 74, KEY_STOP: 70, KEY_FF: 72, KEY_RW: 69, KEY_REC: 192, KEY_TOOLS: 75, KEY_INFO: 31,
    KEY_MENU: 262, KEY_CH_UP: 68, KEY_CH_DOWN: 65, KEY_VOL_UP: 7, KEY_VOL_DOWN: 11, KEY_MUTE: 27,
    KEY_PANEL_ENTER: 309, KEY_EMODE: 148, KEY_SOURCE: 222, KEY_PRECH: 259, KEY_PANEL_VOL_UP: 203, KEY_PANEL_VOL_DOWN: 204 };
  for (var n in k) this[n] = k[n];
};
(function () {
  var t = new Common.API.TVKeyValue();
  var map = { ArrowLeft: t.KEY_LEFT, ArrowRight: t.KEY_RIGHT, ArrowUp: t.KEY_UP, ArrowDown: t.KEY_DOWN,
    Enter: t.KEY_ENTER, Backspace: t.KEY_RETURN, Escape: t.KEY_EXIT, KeyR: t.KEY_RED, KeyG: t.KEY_GREEN,
    KeyY: t.KEY_YELLOW, KeyB: t.KEY_BLUE, KeyP: t.KEY_PLAY, Space: t.KEY_PAUSE, KeyS: t.KEY_STOP,
    KeyT: t.KEY_TOOLS, KeyI: t.KEY_INFO, Digit0: t.KEY_0, Digit1: t.KEY_1, Digit2: t.KEY_2, Digit3: t.KEY_3,
    Digit4: t.KEY_4, Digit5: t.KEY_5, Digit6: t.KEY_6, Digit7: t.KEY_7, Digit8: t.KEY_8, Digit9: t.KEY_9 };
  function relay(e) {
    if (e.orsay || !(e.code in map)) return;
    e.stopImmediatePropagation(); e.preventDefault();
    var f = new KeyboardEvent(e.type, { bubbles: true, cancelable: true, key: e.key, code: e.code });
    Object.defineProperty(f, 'keyCode', { get: function () { return map[e.code]; } });
    Object.defineProperty(f, 'which', { get: function () { return map[e.code]; } });
    f.orsay = true;
    /* the games listen on a focused anchor (onkeydown), as the TV focuses it */
    var a = document.activeElement && document.activeElement !== document.body ? document.activeElement : (document.getElementById('anchor') || document.body);
    a.dispatchEvent(f);
  }
  window.addEventListener('keydown', relay, true);
  window.addEventListener('keyup', relay, true);
})();
