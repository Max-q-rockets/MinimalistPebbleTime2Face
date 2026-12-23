// PebbleKit JS companion for "Simple Info Face".
//
// The watch has no GPS, so we get a fix from the phone and send it over.
// The watch caches it and recomputes sunrise/sunset locally each day,
// so the face stays correct even with the phone away.

var Clay = require('@rebble/clay');
var clayConfig = require('./config');

// Clay handles the showConfiguration and webviewclosed events itself and
// sends each config item using its messageKey name, which the build maps
// to MESSAGE_KEY_ShowSeconds on the C side. "ShowSeconds" must therefore
// stay listed in package.json's messageKeys array.
var clay = new Clay(clayConfig);

// Location still uses plain numeric keys, which PebbleKit JS accepts
// without them being declared.
var APPKEY_LATITUDE = 0;
var APPKEY_LONGITUDE = 1;

function locationSuccess(pos) {
  var dictionary = {};
  dictionary[APPKEY_LATITUDE] = Math.round(pos.coords.latitude * 1000000);
  dictionary[APPKEY_LONGITUDE] = Math.round(pos.coords.longitude * 1000000);

  console.log('Got fix, sending: ' + JSON.stringify(dictionary));

  Pebble.sendAppMessage(dictionary,
    function(e) {
      console.log('Location sent OK');
    },
    function(e) {
      console.log('Location send FAILED: ' + JSON.stringify(e));
    }
  );
}

function locationError(err) {
  // code 1 = PERMISSION_DENIED (usually the "location" capability is
  // missing, or the phone denied the Pebble app location access)
  // code 2 = POSITION_UNAVAILABLE, code 3 = TIMEOUT
  console.log('Location ERROR code ' + err.code + ': ' + err.message);
}

function getLocation() {
  if (!navigator.geolocation) {
    console.log('navigator.geolocation is UNAVAILABLE');
    return;
  }
  console.log('Requesting location...');
  navigator.geolocation.getCurrentPosition(
    locationSuccess,
    locationError,
    { timeout: 15000, maximumAge: 0 }
  );
}

Pebble.addEventListener('ready',
  function(e) {
    console.log('PebbleKit JS ready!');
    getLocation();
  }
);

// The watch asks for a fresh fix on a timer. This is the path that
// actually keeps the face current while travelling: PebbleKit JS is
// killed when idle, so a setInterval() here would silently stop firing,
// whereas the watch is always running and can always wake us.
Pebble.addEventListener('appmessage',
  function(e) {
    console.log('Watch requested a location update');
    getLocation();
  }
);
