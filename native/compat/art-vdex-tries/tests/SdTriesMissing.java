public final class SdTriesMissing {
  public static int typed(RuntimeException value) {
    try {
      throw value;
    } catch (MissingCatchType neverPackaged) {
      return -1;
    } catch (RuntimeException expected) {
      if (expected != value) throw new AssertionError();
      return 42;
    }
  }
}
class MissingCatchType extends RuntimeException {}
