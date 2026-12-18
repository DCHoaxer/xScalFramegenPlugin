int runDlssCameraConstantsTests();
int runStreamlineFrameCoordinatorTests();

int main()
{
    int failures = 0;
    failures += runDlssCameraConstantsTests();
    failures += runStreamlineFrameCoordinatorTests();
    return failures == 0 ? 0 : 1;
}
