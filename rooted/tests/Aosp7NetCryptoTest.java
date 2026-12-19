import java.io.ByteArrayInputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.MessageDigest;
import java.security.Security;
import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;
import javax.net.ssl.HttpsURLConnection;
import javax.xml.parsers.DocumentBuilderFactory;
import javax.xml.xpath.XPathFactory;
import org.w3c.dom.Document;

public final class Aosp7NetCryptoTest {
    public static void main(String[] args) throws Exception {
        // 1. CRYPTO_OK (Conscrypt + BouncyCastle + libjavacrypto.so + libcrypto.so)
        MessageDigest sha = MessageDigest.getInstance("SHA-256");
        byte[] digest = sha.digest("AOSP7-QNX-M4A".getBytes(StandardCharsets.UTF_8));
        KeyGenerator kg = KeyGenerator.getInstance("AES");
        kg.init(128);
        SecretKey key = kg.generateKey();
        byte[] iv = new byte[12];
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
        cipher.init(Cipher.ENCRYPT_MODE, key, new GCMParameterSpec(128, iv));
        byte[] ct = cipher.doFinal("secret-payload".getBytes(StandardCharsets.UTF_8));
        KeyPairGenerator kpg = KeyPairGenerator.getInstance("EC");
        kpg.initialize(256);
        KeyPair kp = kpg.generateKeyPair();
        System.out.println("CRYPTO_OK providers=" + Security.getProviders().length
                + " sha0=" + (digest[0] & 0xff)
                + " gcmLen=" + ct.length
                + " ecAlg=" + kp.getPublic().getAlgorithm());

        // 2. XML_OK (apache-xml + libexpat)
        String xml = "<root attr=\"bb10\"><msg>AOSP7-XML</msg></root>";
        Document doc = DocumentBuilderFactory.newInstance()
                .newDocumentBuilder()
                .parse(new ByteArrayInputStream(xml.getBytes(StandardCharsets.UTF_8)));
        String val = XPathFactory.newInstance().newXPath().evaluate("/root/msg/text()", doc);
        if (!"AOSP7-XML".equals(val)) {
            throw new AssertionError("Unexpected XPath value: " + val);
        }
        System.out.println("XML_OK val=" + val);

        // 3. TLS_OK (OkHttp + Conscrypt + BoringSSL libssl + CA certs)
        URL url = new URL("https://www.google.com/generate_204");
        HttpsURLConnection conn = (HttpsURLConnection) url.openConnection();
        conn.setConnectTimeout(15000);
        conn.setReadTimeout(15000);
        conn.setRequestMethod("GET");
        int code = conn.getResponseCode();
        String suite = conn.getCipherSuite();
        try (InputStream is = (code >= 400 ? conn.getErrorStream() : conn.getInputStream())) {
            if (is != null) {
                byte[] buf = new byte[256];
                while (is.read(buf) > 0) {
                    // drain
                }
            }
        }
        conn.disconnect();
        if (code != 204 && code != 200) {
            throw new AssertionError("Unexpected HTTP status: " + code);
        }
        System.out.println("TLS_OK status=" + code + " cipher=" + suite);
        System.out.println("ALL_AOSP7_M4A_OK");
    }
}
