import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.util.TimeZone;
import java.util.regex.Pattern;
import java.util.zip.CRC32;

public final class Aosp7Hello {
    public static void main(String[] args) throws Exception {
        String vmName = System.getProperty("java.vm.name");
        String vmVer = System.getProperty("java.vm.version");
        System.out.println("VM_OK name=" + vmName + " version=" + vmVer);

        double sq = StrictMath.sqrt(144.0);
        BigInteger bn = new BigInteger("12345678901234567890").multiply(BigInteger.valueOf(2));
        System.out.println("MATH_OK sqrt=" + sq + " bn=" + bn.toString());

        boolean rx = Pattern.compile("BB(\\d+)").matcher("BB10-AOSP7").find();
        String tzId = TimeZone.getTimeZone("UTC").getID();
        System.out.println("ICU_OK regex=" + rx + " tz=" + tzId);

        CRC32 crc = new CRC32();
        byte[] payload = "AOSP7-QNX".getBytes(StandardCharsets.UTF_8);
        crc.update(payload);
        System.out.println("ZIP_OK crc=" + Long.toHexString(crc.getValue()));

        String tmpDir = System.getProperty("java.io.tmpdir", "/tmp");
        File tmp = new File(tmpDir, "aosp7_hello_probe.txt");
        try (FileOutputStream fos = new FileOutputStream(tmp)) {
            fos.write(payload);
        }
        byte[] readBack = new byte[payload.length];
        int n;
        try (FileInputStream fis = new FileInputStream(tmp)) {
            n = fis.read(readBack);
        }
        tmp.delete();
        String roundtrip = new String(readBack, 0, n, StandardCharsets.UTF_8);
        if (!"AOSP7-QNX".equals(roundtrip)) {
            throw new AssertionError("IO roundtrip mismatch: " + roundtrip);
        }
        System.out.println("IO_OK tmp=" + roundtrip);
        System.out.println("ALL_AOSP7_ART_JAVA_OK");
    }
}
