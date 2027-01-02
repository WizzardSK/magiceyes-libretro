/* portux: the core's remote (RetroPad) keys, handed in by the helper as Samsung key codes */
window.__portuxKey = function (code, down) {
  var f = new KeyboardEvent(down ? 'keydown' : 'keyup', { bubbles: true, cancelable: true });
  Object.defineProperty(f, 'keyCode', { get: function () { return code; } });
  Object.defineProperty(f, 'which', { get: function () { return code; } });
  f.orsay = true;
  var a = document.activeElement && document.activeElement !== document.body ? document.activeElement
        : (document.getElementById('anchor') || document.body);
  a.dispatchEvent(f);
};
