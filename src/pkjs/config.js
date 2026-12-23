// Clay configuration page definition.
//
// Each "messageKey" here is just an identifier used inside the config
// page and in the response object. It does NOT need to be declared in
// package.json's messageKeys array, because index.js handles the
// webviewclosed event manually and maps these names onto the numeric
// AppMessage keys the watch already uses.

module.exports = [
  {
    "type": "heading",
    "defaultValue": "Watchface Settings"
  },
  {
    "type": "section",
    "items": [
      {
        "type": "heading",
        "defaultValue": "Display"
      },
      {
        "type": "toggle",
        "messageKey": "ShowSeconds",
        "label": "Show seconds",
        "defaultValue": true,
        "description": "Turning this off lets the watch tick once a minute instead of once a second, which uses noticeably less battery."
      }
    ]
  },
  {
    "type": "submit",
    "defaultValue": "Save Settings"
  }
];
