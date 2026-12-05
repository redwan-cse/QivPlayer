@{
    Severity     = @('Error', 'Warning')
    ExcludeRules = @(
        # Interactive build/test CLI scripts intentionally print colored status with Write-Host.
        'PSAvoidUsingWriteHost'
    )
}
