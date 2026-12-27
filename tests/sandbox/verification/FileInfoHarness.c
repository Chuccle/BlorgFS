#include "Proof.h"
#include "Reply.h"
#include "Driver.h"
#include "FileInfo.c"

struct GLOBAL global;

ULONG64 BlorgFileIndex(ULONG64 Index, const UNICODE_STRING* Name)
{
    ULONG64 any;

    __CPROVER_assert(BLORGFS_FILE_INDEX_SEED == Index, "an index is of the whole path");
    return any;
}

void FileInfoQueryHarness(void)
{
    IRP irp;
    IO_STACK_LOCATION stack;
    FILE_OBJECT fileObject;
    COMMON_CONTEXT node;

    node.FullPath.Buffer = malloc(node.FullPath.Length);
    __CPROVER_assume(NULL != node.FullPath.Buffer);

    fileObject.FsContext = &node;
    stack.FileObject = &fileObject;

    const ULONG length = stack.Parameters.QueryFile.Length;
    AnyReply(&irp, length, (FileAllInformation == stack.Parameters.QueryFile.FileInformationClass) ? sizeof(WCHAR) + sizeof(ULONG) : 0);

    const NTSTATUS status = FileInfoQuery(&irp, &stack);

    CheckReply(&irp, length, status);

    if (0 != NameBytes)
    {
        __CPROVER_assert(NameSource == node.FullPath.Buffer && NameBytes <= node.FullPath.Length, "a name is the node's");
        REACHED("a name was returned");
    }
}
