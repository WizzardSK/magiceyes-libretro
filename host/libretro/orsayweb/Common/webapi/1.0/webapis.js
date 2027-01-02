/* Samsung webapis (2012-2014 TVs), as far as a game needs it to load: every member is a stub
   that can be called, read further or ignored (no TV services here) */
(function () {
  function stub(name) {
    var f = function () { return stub(name + '()'); };
    return new Proxy(f, {
      get: function (t, k) {
        if (k === Symbol.toPrimitive) return function () { return 0; };
        if (k === 'toString' || k === 'valueOf') return function () { return ''; };
        if (k === 'then') return undefined;
        if (!(k in t)) t[k] = stub(name + '.' + String(k));
        return t[k];
      },
      apply: function () { return undefined; }
    });
  }
  window.webapis = window.webapis || stub('webapis');
  window.deviceapis = window.deviceapis || stub('deviceapis');
})();
