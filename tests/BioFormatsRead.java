import java.io.BufferedOutputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;

import loci.common.DebugTools;
import loci.common.services.ServiceFactory;
import loci.common.xml.XMLTools;
import loci.formats.FormatTools;
import loci.formats.ImageReader;
import loci.formats.meta.IMetadata;
import loci.formats.services.OMEXMLService;

/**
 * Reads files with Bio-Formats, the reader behind Fiji and OMERO, and writes what it sees for
 * validate_outputs.py: the reader it chose, the OME-XML it built, and every plane in TCZ order.
 * An .xml argument is checked against the OME schema with the Bio-Formats validator instead.
 *
 * Usage: java -cp bioformats_package.jar BioFormatsRead.java <output directory> <file>...
 */
public class BioFormatsRead {
    public static void main(String[] args) throws Exception {
        DebugTools.setRootLevel("WARN");
        Path out = Paths.get(args[0]);
        OMEXMLService service = new ServiceFactory().getInstance(OMEXMLService.class);
        for (int i = 1; i < args.length; i++) {
            Path dir = out.resolve(Integer.toString(i - 1));
            Files.createDirectories(dir);
            if (args[i].endsWith(".xml")) {
                boolean valid = XMLTools.validateXML(Files.readString(Paths.get(args[i])));
                Files.writeString(dir.resolve("valid"), Boolean.toString(valid));
                continue;
            }
            IMetadata meta = service.createOMEXMLMetadata();
            try (ImageReader reader = new ImageReader()) {
                reader.setMetadataStore(meta);
                reader.setId(args[i]);
                StringBuilder info = new StringBuilder(reader.getFormat()).append('\n');
                for (int s = 0; s < reader.getSeriesCount(); s++) {
                    reader.setSeries(s);
                    info.append(reader.getSizeX()).append(' ').append(reader.getSizeY())
                        .append(' ').append(reader.getSizeZ()).append(' ').append(reader.getSizeC())
                        .append(' ').append(reader.getSizeT()).append(' ')
                        .append(FormatTools.getPixelTypeString(reader.getPixelType())).append(' ')
                        .append(reader.isLittleEndian()).append(' ').append(reader.getRGBChannelCount())
                        .append('\n');
                    try (OutputStream raw = new BufferedOutputStream(
                            Files.newOutputStream(dir.resolve(s + ".raw")))) {
                        for (int t = 0; t < reader.getSizeT(); t++)
                            for (int c = 0; c < reader.getEffectiveSizeC(); c++)
                                for (int z = 0; z < reader.getSizeZ(); z++)
                                    raw.write(reader.openBytes(reader.getIndex(z, c, t)));
                    }
                }
                Files.writeString(dir.resolve("info"), info);
                Files.writeString(dir.resolve("ome.xml"), service.getOMEXML(meta));
            }
        }
    }
}
