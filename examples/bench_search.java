public class bench_search {
  public static void main(String[] args) {
    int n = args.length > 0 ? Integer.parseInt(args[0]) : 1000;
    String data = "臺北,東京,".repeat(n);
    long sum = 0;
    int pos = data.indexOf(",");
    while (pos >= 0) {
      sum += pos;
      pos = data.indexOf(",", pos + 1);
    }
    pos = data.lastIndexOf(",");
    while (pos >= 0) {
      sum += pos;
      pos = data.lastIndexOf(",", pos - 1);
    }
    System.out.println(sum);
  }
}
