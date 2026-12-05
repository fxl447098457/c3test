Attribute VB_Name = "W4"
Option Explicit

Sub T()
    Dim o As Object
    Dim i As Long
    For i = 1 To 2
        With o
            .P1 (2) * 3
        End With
    Next i
End Sub
