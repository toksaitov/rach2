// The fixture's Firefox settings: its own home page, and no first-start pages.
user_pref("browser.startup.page", 1);
user_pref("browser.startup.homepage", "file:///home/apprun/Documents/fixture.html");
user_pref("browser.aboutwelcome.enabled", false);
user_pref("trailhead.firstrun.didSeeAboutWelcome", true);
user_pref("browser.shell.checkDefaultBrowser", false);
user_pref("datareporting.policy.dataSubmissionPolicyBypassNotification", true);
user_pref("browser.startup.homepage_override.mstone", "ignore");
