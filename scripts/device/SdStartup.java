/** Monotonic startup phases; never include application data or account values.
 *  mono_ms uses CLOCK_MONOTONIC, the same clock as native SDHOST=phase lines. */
public final class SdStartup {
    private static final long origin=System.nanoTime();
    public static void phase(String name){long now=System.nanoTime();System.err.println("SDSTARTUP=phase|name="+name+"|elapsed_ms="+(now-origin)/1000000+"|mono_ms="+now/1000000);}
    private SdStartup(){}
}
