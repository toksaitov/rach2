# The user test's second ordinary account, beside the development login's
# `test`. Neither has a password here: the tester gives each one for the round.
{
  users.users.second = {
    isNormalUser = true;
    description = "Second";
  };
}
