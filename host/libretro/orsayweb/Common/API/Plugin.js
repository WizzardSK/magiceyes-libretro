/* Samsung Orsay Common.API.Plugin: banner, screen saver, key registration; nothing to do in a browser */
var Common = window.Common || {}; Common.API = Common.API || {};
Common.API.Plugin = function () {};
['SetBannerState','registKey','unregistKey','registIMEKey','unregistIMEKey','registFullWidgetKey','registPartWidgetKey',
 'setOnScreenSaver','setOffScreenSaver','hideIcon','showIcon','setOnIdleEvent','SetBanner','setOnIdle','setOffIdleEvent'].forEach(function (n) {
  Common.API.Plugin.prototype[n] = function () { return 1; };
});
