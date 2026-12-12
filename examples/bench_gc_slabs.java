public class bench_gc_slabs {
  private static final int BUFFER_WORDS = 32768;
  private static final int REFERENCES_PER_BUFFER = 128;

  public static void main(String[] args) {
    int n = args.length == 0 ? 1024 : Integer.parseInt(args[0]);
    int rounds = args.length < 2 ? 1 : Integer.parseInt(args[1]);
    if (n <= 0 || (n & (n - 1)) != 0 || n > Integer.MAX_VALUE / REFERENCES_PER_BUFFER || rounds <= 0) {
      throw new IllegalArgumentException("expected a power-of-two buffer count and positive rounds");
    }
    int[][] buffers = new int[n][];
    for (int i = 0; i < n; i++) {
      buffers[i] = new int[BUFFER_WORDS];
      buffers[i][0] = i + 1;
    }
    int[][] refs = new int[n * REFERENCES_PER_BUFFER][];
    for (int i = 0, x = 0; i < refs.length; i++) {
      x = (5 * x + 1) & (n - 1);
      refs[i] = buffers[x];
    }
    buffers = null;
    long start = System.nanoTime();
    for (int i = 0; i < rounds; i++) {
      System.gc();
    }
    long elapsed = System.nanoTime() - start;
    long checksum = 0;
    for (int i = 0; i < refs.length; i++) {
      checksum += refs[i][0];
    }
    if (checksum != (long) n * (n + 1) / 2 * REFERENCES_PER_BUFFER) {
      throw new AssertionError("lost a reachable buffer");
    }
    System.out.println("gc-ns=" + elapsed + " rounds=" + rounds);
    System.out.println(checksum);
  }
}
