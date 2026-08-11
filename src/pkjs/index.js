// PebbleKit JS companion for "Simple Info Face".
//
// The watch has no GPS, so we get a fix from the phone and send it over.
// The watch caches it and recomputes sunrise/sunset locally each day,
// so the face stays correct even with the phone away.

// Must match APPKEY_LATITUDE / APPKEY_LONGITUDE in src/c/main.c.
// PebbleKit JS accepts string-integer keys without declaring them.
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
    { timeout: 15000, maximumAge: 60000 }
  );
}

Pebble.addEventListener('ready',
  function(e) {
    console.log('PebbleKit JS ready!');
    getLocation();
    // Retry hourly so a failed or stale first fix eventually corrects,
    // and so the face follows you across time zones.
    setInterval(getLocation, 60 * 60 * 1000);
  }
);
