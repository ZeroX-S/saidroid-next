public final class SdTriesSecondary {
  public static RuntimeException run(RuntimeException failure) {
    try {
      throw failure;
    } catch (IllegalArgumentException unexpected) {
      throw new AssertionError(unexpected);
    } catch (RuntimeException same) {
      return same;
    }
  }
  public static int noHandlers(int value) { return value + 1; }
}
