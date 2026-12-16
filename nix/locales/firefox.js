// firefox.js: ask Firefox for the languages of the session, which it reads
// from the environment through AutoConfig as it starts.
//
// intl.locale.requested lists the languages Firefox asks for, in order; it
// shows the first that it has a language pack for, and English when it has
// none. The list is the session's, as gettext takes it: LANGUAGE, unless the
// locale is C or POSIX, and else the language of LC_ALL, LC_MESSAGES or LANG.
// A Kyrgyz session, LANGUAGE=ky:ru, so gets Russian, since Mozilla makes no
// Kyrgyz pack. This is the pref's default value, which a language the user
// picks in Settings replaces.
(function () {
  var locale = getenv("LC_ALL") || getenv("LC_MESSAGES") || getenv("LANG") || "";
  var name = locale.replace(/[.@].*/, "");
  if (name == "" || name == "C" || name == "POSIX") {
    return;
  }
  var tags = [];
  for (var each of (getenv("LANGUAGE") || name).split(":")) {
    var tag = each.replace(/[.@].*/, "").replace("_", "-");
    if (tag != "" && tag != "C" && tag != "POSIX") {
      tags.push(tag);
    }
  }
  if (tags.length > 0) {
    defaultPref("intl.locale.requested", tags.join(","));
  }
})();
