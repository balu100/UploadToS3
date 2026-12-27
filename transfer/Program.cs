using System;
using System.IO;
using System.Text;
using System.Collections.Generic;
using System.Globalization;
using System.Linq;
using System.Security.Cryptography;
using System.Threading.Tasks;
using System.Web.Script.Serialization;
using Amazon.S3;
using Amazon.S3.Model;
using Amazon.Runtime;
using Amazon.Runtime.CredentialManagement;

class Program
{
    const int MiB = 1048576;
    static AmazonS3Client client;
    static string bucket, acl, root;
    static bool verify;
    static readonly JavaScriptSerializer json = new JavaScriptSerializer();
    public class Checkpoint
    {
        public string Id;
        public List<string> Tags = new List<string>();
        public List<string> Hashes = new List<string>();
    }
    static string Hash(byte[] bytes, int count)
    {
        using (var h = SHA256.Create()) return BitConverter.ToString(h.ComputeHash(bytes, 0, count)).Replace("-", "");
    }
    static void Save(string path, Checkpoint state)
    {
        var temp = path + ".tmp";
        File.WriteAllText(temp, json.Serialize(state));
        if (File.Exists(path)) File.Replace(temp, path, null);
        else File.Move(temp, path);
    }
    static void Progress(long done, long total)
    {
        Console.WriteLine("{0:F2}% {1} B / {2} B", done * 100.0 / Math.Max(1, total), done, total);
    }
    static void Verify(string key, long length)
    {
        var meta = client.GetObjectMetadata(new GetObjectMetadataRequest { BucketName=bucket, Key=key });
        if (meta.ContentLength != length) throw new IOException("Remote size mismatch");
    }
    static void Multipart(string path, string key, int partSize)
    {
        using (var stream = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.Read))
        {
            if (stream.Length == 0 || stream.Length > 10000L * partSize)
                throw new IOException("Invalid part count. Increase resume_part_mib.");
            var identity = Encoding.UTF8.GetBytes(string.Join("\n", client.Config.ServiceURL, bucket, key,
                Path.GetFullPath(path), stream.Length, File.GetLastWriteTimeUtc(path).Ticks, partSize, acl));
            var file = Path.Combine(root, Hash(identity, identity.Length) + ".json");
            var buffer = new byte[partSize];
            var state = File.Exists(file) ? json.Deserialize<Checkpoint>(File.ReadAllText(file)) : null;
            if (state != null)
            {
                try
                {
                    var remote = client.ListParts(new ListPartsRequest { BucketName=bucket, Key=key, UploadId=state.Id, MaxParts=1 });
                    if (state.Tags.Count > 0 && remote.Parts?.FirstOrDefault()?.ETag != state.Tags[0])
                        throw new IOException("Remote upload changed. Refusing to combine parts.");
                }
                catch (AmazonS3Exception e) when (e.ErrorCode == "NoSuchUpload")
                {
                    File.Delete(file);
                    state = null;
                }
            }
            if (state == null)
            {
                var begin = new InitiateMultipartUploadRequest { BucketName=bucket, Key=key };
                if (acl.Length > 0) begin.CannedACL = new S3CannedACL(acl);
                state = new Checkpoint { Id=client.InitiateMultipartUpload(begin).UploadId };
                Save(file, state);
            }
            for (int i=0; stream.Position < stream.Length; ++i)
            {
                int count = (int)Math.Min(partSize, stream.Length-stream.Position);
                for (int offset=0; offset<count;)
                {
                    int n = stream.Read(buffer, offset, count-offset);
                    if (n==0) throw new EndOfStreamException();
                    offset+=n;
                }
                string digest = Hash(buffer, count);
                if (i < state.Tags.Count)
                {
                    if (state.Hashes[i] != digest) throw new IOException("Source changed since upload. Refusing to combine parts.");
                }
                else
                {
                    var request = new UploadPartRequest { BucketName=bucket, Key=key, UploadId=state.Id,
                        PartNumber=i+1, PartSize=count, InputStream=new MemoryStream(buffer,0,count,false),
                        IsLastPart=stream.Position==stream.Length, UseChunkEncoding=false };
                    long start = stream.Position-count;
                    long previous = 0;
                    request.StreamTransferProgress += (sender, e) => {
                        if (e.TransferredBytes-previous >= MiB) {
                            previous = e.TransferredBytes;
                            Progress(start+previous, stream.Length);
                        }
                    };
                    var part = client.UploadPart(request);
                    state.Tags.Add(part.ETag);
                    state.Hashes.Add(digest);
                    Save(file, state);
                }
                Progress(stream.Position, stream.Length);
            }
            var finish = new CompleteMultipartUploadRequest { BucketName=bucket, Key=key, UploadId=state.Id,
                PartETags=state.Tags.Select((tag,i)=>new PartETag(i+1,tag)).ToList() };
            client.CompleteMultipartUpload(finish);
            File.Delete(file);
            Verify(key, stream.Length);
        }
    }

    static int Main(string[] args)
    {
        CultureInfo.CurrentCulture = CultureInfo.InvariantCulture;
        try
        {
            var mode=args[0];
            bucket=args[3]; root=args[5]; acl=args[6]; verify=args[7]=="1";
            AWSCredentials creds;
            if (args[4]=="env") creds=new EnvironmentVariablesAWSCredentials();
            else if (!new CredentialProfileStoreChain(args[4]).TryGetAWSCredentials("default",out creds))
                throw new IOException("Cannot read default profile");
            var config = new AmazonS3Config { ServiceURL=args[1], AuthenticationRegion=args[2], ForcePathStyle=true,
                RequestChecksumCalculation=RequestChecksumCalculation.WHEN_REQUIRED, MaxErrorRetry=2 };
            using (client=new AmazonS3Client(creds,config))
            {
                if (mode=="verify") Verify(args[8], long.Parse(args[9]));
                else if (mode=="resume") Multipart(args[8],args[9],checked(int.Parse(args[10])*MiB));
                else if (mode=="batch")
                {
                    var lines=File.ReadAllLines(args[8]);
                    int done=0;
                    object sync=new object();
                    Parallel.For(0,lines.Length,new ParallelOptions {MaxDegreeOfParallelism=6}, (i,loop)=>{
                        var fields=lines[i].Split('\t');
                        try
                        {
                            var put=new PutObjectRequest {BucketName=bucket,Key=fields[1],FilePath=fields[0],UseChunkEncoding=false};
                            if (acl.Length>0) put.CannedACL=new S3CannedACL(acl);
                            client.PutObject(put);
                            if (verify) Verify(fields[1],long.Parse(fields[2]));
                            lock(sync)
                            {
                                File.AppendAllText(args[8]+".ok",i+"\n");
                                Progress(++done,lines.Length);
                            }
                        }
                        catch { loop.Stop(); throw; }
                    });
                }
                else throw new ArgumentException("Unknown operation");
            }
            return 0;
        }
        catch (Exception error)
        {
            var e=error.GetBaseException();
            if (e is AggregateException group) e=group.Flatten().InnerExceptions[0];
            Console.Error.WriteLine("ERROR " + (e is AmazonS3Exception s ? s.ErrorCode+" HTTP "+(int)s.StatusCode : e.GetType().Name+" "+e.Message));
            return 1;
        }
    }
}
