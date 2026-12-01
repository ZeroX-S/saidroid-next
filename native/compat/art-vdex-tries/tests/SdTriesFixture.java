public final class SdTriesFixture {
  static final LeafFailure LEAF = new LeafFailure();
  static final OtherFailure OTHER = new OtherFailure();
  static int finallyCount;

  static int noHandlers(int x) { return (x + 2) * 3; }

  static void throwWithoutHandlers(int kind) {
    if (kind == 1) throw LEAF;
    if (kind == 2) throw OTHER;
  }

  static int typed(int kind) {
    try {
      throwWithoutHandlers(kind);
      return 0;
    } catch (UnusedCatchOnly e) {
      return 40;
    } catch (LeafFailure e) {
      check(e == LEAF);
      return 10;
    } catch (RuntimeException e) {
      check(e == OTHER);
      return 20;
    } finally {
      finallyCount++;
    }
  }

  static int sharedHandler(int kind) {
    try {
      throwWithoutHandlers(kind);
      return 0;
    } catch (LeafFailure | OtherFailure e) {
      return e == LEAF ? 11 : 21;
    }
  }

  static RuntimeException rethrow() {
    try {
      try {
        throwWithoutHandlers(1);
      } finally {
        finallyCount += 10;
      }
    } catch (RuntimeException e) {
      return e;
    }
    throw new AssertionError();
  }

  static int disjoint(int kind) {
    if (kind == 1) {
      try {
        throwWithoutHandlers(1);
      } catch (LeafFailure e) {
        return e == LEAF ? 13 : -1;
      }
    }
    if (kind == 2) {
      try {
        throwWithoutHandlers(2);
      } catch (OtherFailure e) {
        return e == OTHER ? 23 : -1;
      }
    }
    throwWithoutHandlers(kind);
    return 0;
  }

  static native void noCode();

  static void check(boolean ok) {
    if (!ok) throw new AssertionError();
  }

  public static void main(String[] args) {
    check(noHandlers(4) == 18);
    check(typed(0) == 0 && typed(1) == 10 && typed(2) == 20);
    check(sharedHandler(1) == 11 && sharedHandler(2) == 21);
    check(rethrow() == LEAF && finallyCount == 13);
    check(disjoint(0) == 0 && disjoint(1) == 13 && disjoint(2) == 23);
    check(SdTriesSecondary.run(LEAF) == LEAF && SdTriesSecondary.noHandlers(41) == 42);
    check(SdTriesAbstract.call(2) == 3);
    String missing;
    try {
      missing = Integer.toString(SdTriesMissing.typed(LEAF));
    } catch (LinkageError absentAtRuntime) {
      missing = absentAtRuntime.getClass().getName();
    }
    System.out.println("SD_TRIES_FIXTURE=pass|typed=both|rethrow=original|finally=13"
        + "|multidex=original|missing=" + missing);
  }
}

final class LeafFailure extends RuntimeException {}
final class OtherFailure extends RuntimeException {}
final class UnusedCatchOnly extends RuntimeException {}
abstract class SdTriesAbstract {
  abstract int noCode();
  static int call(int x) { return x + 1; }
}
