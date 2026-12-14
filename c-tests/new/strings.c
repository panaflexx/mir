/* Regression test for the built-in String methods (ClassyC).
 *
 * Self-validating: main() returns 0 on success, otherwise the number of failed
 * checks.  Uses the current API (newdocs/03-strings.md): PascalCase methods,
 * and positional Replace returns a new String, leaving the receiver alone.
 * The suite runs with -fno-exceptions, so nothing here may throw (Substr with
 * pos past the end does).
 */
int printf (const char *, ...);
int strcmp (const char *, const char *);

static int fails;

static void check (int cond, const char *label) {
  if (!cond) {
    printf ("FAIL: %s\n", label);
    fails++;
  }
}

int main (void) {
  String s = "Hello, this is a test";

  /* Length / IndexOf.  A miss is -1. */
  check (s.Length () == 21, "length");
  check (s.IndexOf ("this") == 7, "index");
  check (s.IndexOf ("nope") == -1, "index-miss");
  check (s.IndexOf ("") == 0, "index-empty");

  /* Substr (with clamping) */
  String sub = s.Substr (0, 5);
  check (strcmp (sub, "Hello") == 0, "substr");
  String tail = s.Substr (17, 100); /* length clamps to end */
  check (strcmp (tail, "test") == 0, "substr-clamp");
  String end = s.Substr (21, 3); /* pos == Length () -> empty */
  check (end.Empty (), "substr-at-end");

  /* positional Replace: a new String, receiver unchanged */
  String r = s.Replace (7, 4, "that");
  check (strcmp (r, "Hello, that is a test") == 0, "replace-positional");
  check (strcmp (s, "Hello, this is a test") == 0, "replace-receiver-unchanged");

  /* Replace every occurrence; predicates */
  String rr = s.Replace ("is", "IS");
  check (strcmp (rr, "Hello, thIS IS a test") == 0, "replace-all");
  check (s.Contains ("is a") && s.StartsWith ("Hello") && s.EndsWith ("test"), "predicates");

  /* null / empty */
  String x;
  check (x == null, "null-default");
  check (x.Empty (), "empty-null");

  String y = "";
  check (y.Empty (), "empty-str");
  check (!s.Empty (), "nonempty");
  check (s != null, "not-null");

  /* UTF-8: 'Grüße' is 5 code points but more bytes */
  String u = "Grüße";
  check (u.Length () == 5, "utf8-length");
  String us = u.Substr (0, 3);
  check (strcmp (us, "Grü") == 0, "utf8-substr");
  check (strcmp (u.Upper (), "GRÜßE") == 0, "utf8-upper");

  if (fails != 0) printf ("strings test: %d failure(s)\n", fails);
  return fails;
}
